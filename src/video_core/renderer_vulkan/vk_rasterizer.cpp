// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <optional>
#include <fstream>
#include <sstream>
#include "common/path_util.h"
#include "common/profiler.h"
#include "video_core/renderer_vulkan/vk_pipeline_stats.h"
#include <boost/container/static_vector.hpp>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <ctime>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <numeric>
#include <ranges>
#include <string>
#include <xxhash.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "common/debug.h"
#include "video_core/renderdoc.h"
#include "core/game_options.h"
#include "core/debug_state.h"
#include "core/diagnostics/diagnostics_hub_registry.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "core/guest_write_watch.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/depth_range.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/memory_diagnostics.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_ordered_dispatch.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_missing_content.h"
#include "video_core/renderer_vulkan/draw_skip.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/amdgpu/pm4_trace.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/internal_scale.h"
#include "video_core/replay/gpu_replay_hooks.h"

namespace Vulkan {

namespace {
/// The streamed copies of one draw or dispatch share one memory manager read lock. Binding
/// only reads guest memory; nothing in it takes the VM writer lock.
struct StreamReadScope {
    explicit StreamReadScope(VideoCore::BufferCache& cache_) : cache{cache_} {
        cache.BeginStreamReads();
    }
    ~StreamReadScope() {
        cache.EndStreamReads();
    }
    StreamReadScope(const StreamReadScope&) = delete;
    StreamReadScope& operator=(const StreamReadScope&) = delete;
    VideoCore::BufferCache& cache;
};

/// Diagnostic allow-list (SHADPS4_SCALED_STORAGE_SHADERS / debug.shadps4.scaled_storage_shaders,
/// comma-separated hex program hashes): when set, only these compute shaders scale their stores.
const std::vector<u64>& ScaledStorageShaders() {
    static const std::vector<u64> list = [] {
        std::string text;
        if (const char* value = std::getenv("SHADPS4_SCALED_STORAGE_SHADERS")) text = value;
#ifdef __ANDROID__
        char prop[PROP_VALUE_MAX]{};
        if (__system_property_get("debug.shadps4.scaled_storage_shaders", prop) > 0) text = prop;
#endif
        std::vector<u64> hashes;
        for (const auto part : std::views::split(text, ',')) {
            std::string item(part.begin(), part.end());
            if (item.starts_with("0x")) item = item.substr(2);
            if (!item.empty()) hashes.push_back(std::strtoull(item.c_str(), nullptr, 16));
        }
        if (!hashes.empty())
            LOG_INFO(Render_Vulkan, "Scaled storage stores limited to {} shader(s)", hashes.size());
        return hashes;
    }();
    return list;
}

/// A compute shader's plain store to a single-level 2D colour image may follow the image's
/// render scale instead of pinning it native. The dispatch keeps the guest grid; the backend
/// maps every store coordinate onto the host extent (EmitImageWrite), so each host texel is
/// written by the guest threads that cover it. Mirrors the backend's SupportsScaledStorage;
/// the texture cache additionally requires the bound view to be the whole image.
bool ScalableStorageWrite(const Shader::Info& stage, const Shader::ImageResource& resource,
                          const AmdGpu::Image& sharp, u32 descriptor) {
    if (const auto& only = ScaledStorageShaders();
        !only.empty() && std::ranges::find(only, stage.pgm_hash) == only.end())
        return false;
    return stage.sw_stage == Shader::SwStage::Compute && resource.is_written &&
           !resource.is_atomic && !resource.requires_native_scale &&
           resource.post_op == Shader::SharpFetchPostOp::None &&
           descriptor < Shader::PushData::MaxScaledBinding &&
           sharp.GetViewType(resource.is_array) == AmdGpu::ImageType::Color2D &&
           sharp.base_level == 0 && sharp.NumViewLevels(resource.is_array) == 1 &&
           !AmdGpu::IsInteger(sharp.GetNumberFmt());
}
/// `upload_diag frame_shape on`: one log line per guest frame (flip epoch) with the draws and
/// dispatches the renderer issued and an order-sensitive hash of their kinds, shaders and
/// primitive types; a frame whose hash differs from both neighbours while those two agree (a
/// one-frame anomaly such as a flicker) also gets its differences from the previous frame
/// logged. Called on the GPU command thread only.
namespace FrameShape {
enum Kind : u32 { Draw = 0, Dispatch = 1, Dropped = 2, Replaced = 3 };
struct Action {
    u64 a{}, b{}; // vs/ps, or cs/0
    u64 rt0{};
    u32 kind{}, prim{}, count{}, instances{};
    float xscale{}, xoffset{}, yscale{}, yoffset{};
    u32 scissor_w{}, scissor_h{};
    bool SameShape(const Action& o) const {
        return kind == o.kind && a == o.a && b == o.b && prim == o.prim;
    }
};
struct Frame {
    u64 epoch{~u64{0}};
    u64 end_us{};
    u64 hash{};
    u32 draws{}, dispatches{}, dropped{}, replaced{}, rect{}, passes{};
    u64 indices{};
    std::vector<Action> actions;
};
std::array<Frame, 3> frames;
u32 newest{};
u32 dumps{};

u64 NowUs() {
    return u64(std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}

std::string Describe(const Action& x) {
    return fmt::format("k{} {:#x}/{:#x} prim={} n={}x{} rt0={:#x} vp={:g},{:g},{:g},{:g} sc={}x{}",
                       x.kind, x.a, x.b, x.prim, x.count, x.instances, x.rt0, x.xscale, x.xoffset,
                       x.yscale, x.yoffset, x.scissor_w, x.scissor_h);
}

void Close(Frame& f) {
    f.end_us = NowUs();
    LOG_INFO(Render_Vulkan,
             "frame_shape epoch={} end_us={} hash={:#018x} draws={} dispatches={} rect={} "
             "dropped={} replaced={} passes={} indices={}",
             f.epoch, f.end_us, f.hash, f.draws, f.dispatches, f.rect, f.dropped, f.replaced,
             f.passes, f.indices);
}

// `mid` is the frame before the newest one; `old` the one before it.
void CheckAnomaly(const Frame& old, const Frame& mid, const Frame& now) {
    if (old.epoch == ~u64{0} || mid.hash == old.hash || mid.hash == now.hash ||
        old.hash != now.hash || dumps >= 64) {
        return;
    }
    ++dumps;
    LOG_INFO(Render_Vulkan, "frame_shape anomaly epoch={} end_us={} actions={} (neighbours {})",
             mid.epoch, mid.end_us, mid.actions.size(), old.actions.size());
    const size_t n = std::max(old.actions.size(), mid.actions.size());
    u32 shown = 0;
    for (size_t i = 0; i < n && shown < 48; ++i) {
        const Action* p = i < old.actions.size() ? &old.actions[i] : nullptr;
        const Action* q = i < mid.actions.size() ? &mid.actions[i] : nullptr;
        if (p && q && p->SameShape(*q)) continue;
        ++shown;
        LOG_INFO(Render_Vulkan, "frame_shape diff #{} prev: {} | this: {}", i,
                 p ? Describe(*p) : "-", q ? Describe(*q) : "-");
    }
}

Frame& Current(u64 epoch) {
    Frame& f = frames[newest];
    if (f.epoch == epoch) return f;
    if (f.epoch != ~u64{0}) {
        Close(f);
        CheckAnomaly(frames[(newest + 1) % 3], frames[(newest + 2) % 3], f);
    }
    newest = (newest + 1) % 3;
    Frame& next = frames[newest];
    next.epoch = epoch;
    next.hash = 0xcbf29ce484222325ull;
    next.draws = next.dispatches = next.dropped = next.replaced = next.rect = next.passes = 0;
    next.indices = 0;
    next.actions.clear();
    return next;
}

void Record(u64 epoch, const AmdGpu::Regs& regs, Action x, bool began_pass = false) {
    if (!VideoCore::UploadDiagnostics::frame_shape.load(std::memory_order_relaxed)) [[likely]]
        return;
    Frame& f = Current(epoch);
    if (x.kind == Draw || x.kind == Dropped) {
        x.prim = static_cast<u32>(regs.primitive_type);
        x.rt0 = regs.color_buffers[0].Address();
        x.xscale = regs.viewports[0].xscale;
        x.xoffset = regs.viewports[0].xoffset;
        x.yscale = regs.viewports[0].yscale;
        x.yoffset = regs.viewports[0].yoffset;
        x.scissor_w = regs.viewport_scissors[0].GetWidth();
        x.scissor_h = regs.viewport_scissors[0].GetHeight();
    }
    for (const u64 v : {u64(x.kind), x.a, x.b, u64(x.prim)}) {
        f.hash = (f.hash ^ v) * 0x100000001b3ull;
    }
    switch (x.kind) {
    case Draw:
        ++f.draws;
        f.indices += x.count;
        f.rect += regs.primitive_type == AmdGpu::PrimitiveType::RectList;
        f.passes += began_pass;
        break;
    case Dispatch: ++f.dispatches; break;
    case Dropped: ++f.dropped; break;
    case Replaced: ++f.replaced; break;
    }
    f.actions.push_back(x);
}

std::pair<u64, u64> StageHashes(const Pipeline& pipeline) {
    const auto stages = pipeline.GetStages();
    const auto* vs = stages[u32(Shader::SwStage::Vertex)];
    const auto* fs = stages[u32(Shader::SwStage::Fragment)];
    return {vs ? vs->pgm_hash : 0, fs ? fs->pgm_hash : 0};
}

/// `upload_diag draw_pairs on`: logs every (VS, PS, primitive type) combination the first time
/// a draw uses it after the switch, with the time on the CLOCK_MONOTONIC base of the capture
/// recordings. A combination that shows up once on a flicker frame and never again points at a
/// draw issued with the wrong pipeline.
std::unordered_set<u64> pairs_seen;
u64 pairs_enabled_us{};
u32 pairs_logged{};
void NotePair(u64 epoch, const AmdGpu::Regs& regs, u64 vs, u64 ps, u32 count) {
    const u32 prim = static_cast<u32>(regs.primitive_type);
    u64 key = 0xcbf29ce484222325ull;
    for (const u64 v : {vs, ps, u64(prim)}) key = (key ^ v) * 0x100000001b3ull;
    if (!pairs_seen.insert(key).second) return;
    const u64 now = NowUs();
    if (pairs_seen.size() == 1) pairs_enabled_us = now;
    if (pairs_logged >= 4096) return;
    ++pairs_logged;
    LOG_INFO(Render_Vulkan,
             "draw_pairs new #{} t={} (+{} ms) epoch={} vs={:#x} ps={:#x} prim={} n={} rt0={:#x} "
             "vp={:g},{:g},{:g},{:g}",
             pairs_seen.size(), now, (now - pairs_enabled_us) / 1000, epoch, vs, ps, prim, count,
             regs.color_buffers[0].Address(), regs.viewports[0].xscale, regs.viewports[0].xoffset,
             regs.viewports[0].yscale, regs.viewports[0].yoffset);
}
} // namespace FrameShape

/// `upload_diag vb_watch on`: the vertex buffer V#s a draw binds are read straight from guest
/// memory (Info::ReadUdReg). Each one is read again once the draw is recorded; a V# that changed
/// meanwhile was being written by the guest while the GPU command thread used it. A V# whose
/// base is not mapped guest memory is logged with two later re-reads and left unbound.
namespace VbWatch {
struct Entry {
    VAddr addr{};
    std::array<u32, 4> raw{};
    u32 semantic{};
};
std::vector<Entry> entries;
std::atomic<u32> changed_reports{}, invalid_reports{};
std::atomic<u64> checked{}, changed{}, invalid{};

std::array<u32, 4> Read(VAddr addr) {
    std::array<u32, 4> raw{};
    std::memcpy(raw.data(), reinterpret_cast<const void*>(addr), sizeof(raw));
    return raw;
}

void Capture(const Pipeline& pipeline, const Shader::Gcn::FetchShaderData& fetch,
             const Shader::Info& vs) {
    entries.clear();
    for (const auto& attrib : fetch.attributes) {
        if (attrib.sgpr_base == Shader::IR::NumScalarRegs) continue;
        u64 table{};
        std::memcpy(&table, &vs.user_data[attrib.sgpr_base], sizeof(table));
        table &= 0xFFFFFFFFFFFFULL;
        const VAddr addr = table + attrib.dword_offset * 4u;
        entries.push_back({addr, Read(addr), attrib.semantic});
    }
}

std::string Hex(const std::array<u32, 4>& r) {
    return fmt::format("{:08x} {:08x} {:08x} {:08x}", r[0], r[1], r[2], r[3]);
}

void Verify(u64 vs_hash, u64 ps_hash, u64 epoch) {
    for (const auto& e : entries) {
        checked.fetch_add(1, std::memory_order_relaxed);
        const auto now = Read(e.addr);
        if (now == e.raw) continue;
        changed.fetch_add(1, std::memory_order_relaxed);
        if (changed_reports.fetch_add(1, std::memory_order_relaxed) < 128)
            LOG_WARNING(Render_Vulkan,
                        "vb_watch: V# changed during draw epoch={} vs={:#x} ps={:#x} sem={} "
                        "at {:#x}: bound [{}] now [{}]",
                        epoch, vs_hash, ps_hash, e.semantic, e.addr, Hex(e.raw), Hex(now));
    }
    entries.clear();
}

void ReportInvalid(const AmdGpu::Buffer& buffer, u64 vs_hash, u64 epoch) {
    invalid.fetch_add(1, std::memory_order_relaxed);
    if (invalid_reports.fetch_add(1, std::memory_order_relaxed) >= 16) return;
    std::string bound;
    for (const auto& e : entries)
        bound += fmt::format(" sem{}@{:#x}=[{}]", e.semantic, e.addr, Hex(e.raw));
    LOG_WARNING(Render_Vulkan, "vb_watch: unmapped vertex buffer {:#x}+{:#x} epoch={} vs={:#x}:{}",
                u64(buffer.base_address), buffer.GetSize(), epoch, vs_hash, bound);
    for (const int ms : {2, 20}) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        std::string later;
        for (const auto& e : entries)
            later += fmt::format(" sem{}=[{}]", e.semantic, Hex(Read(e.addr)));
        LOG_WARNING(Render_Vulkan, "vb_watch: +{} ms re-read:{}", ms, later);
    }
}
} // namespace VbWatch

/// `upload_diag ub_watch on`: read-only buffers of up to 16 KiB are hashed in guest memory when
/// a draw or dispatch binds them. The first binding of an address and size in a frame (flip
/// epoch) is the reference; a later binding of the same range in the same frame with other
/// contents means the guest changed a buffer the frame still uses. Contents up to 4 KiB are
/// kept so a report can name the first changed dword.
namespace UbWatch {
struct Entry {
    u64 hash{};
    u32 binds{};
    u64 first_shader{};
    std::vector<u32> words;
};
std::unordered_map<u64, Entry> entries; // key: address << 16 | size / 4 (size <= 16 KiB)
u64 epoch_seen{~0ULL};
u32 frame_changes{};
std::atomic<u64> checked{}, changed{};
std::atomic<u32> reports{};

void Check(VAddr addr, u64 size, u64 shader, u64 epoch) {
    if (size == 0 || size > 16_KB || (size & 3) != 0)
        return;
    if (epoch != epoch_seen) {
        if (frame_changes != 0 && epoch_seen != ~0ULL)
            LOG_WARNING(Render_Vulkan, "ub_watch: epoch={} had {} changed buffers", epoch_seen,
                        frame_changes);
        entries.clear();
        epoch_seen = epoch;
        frame_changes = 0;
    }
    if (const u64 n = checked.fetch_add(1, std::memory_order_relaxed) + 1; n % 100000 == 0)
        LOG_INFO(Render_Vulkan, "ub_watch: {} bindings checked, {} changed, {} ranges this frame",
                 n, changed.load(std::memory_order_relaxed), entries.size());
    const auto* data = reinterpret_cast<const u32*>(addr);
    const u64 hash = XXH3_64bits(data, size);
    const u64 key = (u64(addr) << 16) | (size / 4);
    auto [it, fresh] = entries.try_emplace(key);
    auto& e = it->second;
    ++e.binds;
    if (fresh) {
        e.hash = hash;
        e.first_shader = shader;
        if (size <= 4_KB)
            e.words.assign(data, data + size / 4);
        return;
    }
    if (hash == e.hash)
        return;
    changed.fetch_add(1, std::memory_order_relaxed);
    ++frame_changes;
    size_t first = 0, count = 0;
    std::string sample;
    if (!e.words.empty()) {
        first = e.words.size();
        for (size_t i = 0; i < e.words.size(); ++i) {
            if (e.words[i] == data[i])
                continue;
            if (count++ == 0)
                first = i;
            if (count <= 4)
                sample += fmt::format(" [{}] {:08x}->{:08x}", i, e.words[i], data[i]);
        }
        e.words.assign(data, data + size / 4);
    }
    e.hash = hash;
    if (reports.fetch_add(1, std::memory_order_relaxed) >= 256)
        return;
    const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    LOG_WARNING(Render_Vulkan,
                "ub_watch: epoch={} buffer {:#x}+{:#x} changed at bind {} (first bound by {:#x}, "
                "now {:#x}): {} dwords differ, first [{}]{} t={}us",
                epoch, addr, size, e.binds, e.first_shader, shader, count, first, sample, now);
}
} // namespace UbWatch
} // namespace

static bool SkippedByShaderHash(const GraphicsPipeline& pipeline) {
    if (DrawSkip::count.load(std::memory_order_relaxed) == 0) {
        return false;
    }
    const auto stages = pipeline.GetStages();
    const auto hash = [&](Shader::SwStage stage) {
        const auto* info = stages[u32(stage)];
        return info ? info->pgm_hash : u64{};
    };
    return DrawSkip::Matches(hash(Shader::SwStage::Vertex), hash(Shader::SwStage::Fragment));
}

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, shading_settings{EmulatorSettingsImpl::GetInstance()},
      scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    Core::GuestWriteWatch::ArmFromEnvironment();
    {
        // Per game first (Core::GameOptions, off unless the game's profile turns it on), then
        // the environment / debug property for experiments.
        u32 stream_draws_default = Core::GameOptions::StreamSubmitDraws();
        if (!stream_draws_default)
            stream_draws_default = VideoCore::UploadDiagnostics::DefaultStreamSubmitDraws;
        if (const char* env = std::getenv("SHADPS4_STREAM_SUBMIT"); env && *env) {
            stream_draws_default = u32(std::strtoul(env, nullptr, 10));
        }
#ifdef __ANDROID__
        char property[PROP_VALUE_MAX]{};
        if (__system_property_get("debug.shadps4.stream_submit", property) > 0) {
            stream_draws_default = u32(std::strtoul(property, nullptr, 10));
        }
#endif
        VideoCore::UploadDiagnostics::stream_submit_draws.store(stream_draws_default,
                                                                std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan, "Streaming submit: {}",
                 stream_draws_default ? fmt::format("every {} draws", stream_draws_default) : "off");
    }
#ifdef __ANDROID__
    {
        // Register-dirty memos of render targets and render state: 0 off, 1 on, 2 verify.
        char property[PROP_VALUE_MAX]{};
        if (__system_property_get("debug.shadps4.target_memo", property) > 0 &&
            property[0] >= '0' && property[0] <= '2') {
            VideoCore::UploadDiagnostics::target_memo_mode.store(u32(property[0] - '0'));
        }
        if (__system_property_get("debug.shadps4.key_memo", property) > 0 &&
            property[0] >= '0' && property[0] <= '2') {
            VideoCore::UploadDiagnostics::key_memo_mode.store(u32(property[0] - '0'));
        }
        if (__system_property_get("debug.shadps4.sampler_memo", property) > 0 &&
            property[0] >= '0' && property[0] <= '2') {
            VideoCore::UploadDiagnostics::sampler_memo_mode.store(u32(property[0] - '0'));
        }
    }
#endif
    if (GpuBreadcrumbs::Requested()) {
        breadcrumbs = std::make_unique<GpuBreadcrumbs>(instance);
    }
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);
    texture_cache.GetTileManager().SetDriverCache(&pipeline_cache.GetDriverCache());
    buffer_cache.SetMappedBytesQuery([this](VAddr addr, u64 size) {
        u64 bytes{};
        ForEachMappedRangeInRange(addr, size,
                                  [&](const auto& range) { bytes += boost::icl::length(range); });
        return bytes;
    });

    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
        buffer_cache.SubmitStagedStream(info);
    });
}

Rasterizer::~Rasterizer() {
    memory->SetRasterizer(nullptr);
    // The pipeline cache (and its driver cache) is destroyed before the texture cache.
    texture_cache.GetTileManager().SetDriverCache(nullptr);
}

namespace {

u64 SteadyNowNs() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}

// A pipeline built in the middle of a frame in which its draws were dropped stays dropped for
// the rest of that frame, so an object does not appear halfway through it; but never longer
// than this in case no flip arrives.
constexpr u64 HoldBuiltNs = 50'000'000;
// A pipeline still not built after dropping draws this long is waited for instead.
constexpr u64 MaxSkipNs = 3'000'000'000;

// How a draw uses the depth and stencil planes, from the register state (missing-content
// tracking). A plane is "tested" when its old content decides what else the draw writes.
struct DepthStencilUse {
    bool depth_tested;
    bool depth_written;
    bool stencil_tested;
    bool stencil_written;
};

DepthStencilUse GetDepthStencilUse(const AmdGpu::Regs& regs) {
    using AmdGpu::CompareFunc;
    using AmdGpu::StencilFunc;
    const auto& dc = regs.depth_control;
    const auto& sc = regs.stencil_control;
    const auto changes = [](StencilFunc fail, StencilFunc zpass, StencilFunc zfail) {
        return fail != StencilFunc::Keep || zpass != StencilFunc::Keep ||
               zfail != StencilFunc::Keep;
    };
    const bool stencil = dc.stencil_enable;
    const bool back = dc.backface_enable;
    return {
        .depth_tested = dc.depth_enable && dc.depth_func != CompareFunc::Always,
        .depth_written = dc.depth_enable && dc.depth_write_enable,
        .stencil_tested = stencil && (dc.stencil_ref_func != CompareFunc::Always ||
                                      (back && dc.stencil_bf_func != CompareFunc::Always)),
        .stencil_written =
            stencil && ((regs.stencil_ref_front.stencil_write_mask != 0 &&
                         changes(sc.stencil_fail_front, sc.stencil_zpass_front,
                                 sc.stencil_zfail_front)) ||
                        (back && regs.stencil_ref_back.stencil_write_mask != 0 &&
                         changes(sc.stencil_fail_back, sc.stencil_zpass_back,
                                 sc.stencil_zfail_back))),
    };
}

} // namespace

PipelineStats::SkipBlocker Rasterizer::SkipBlockerFor(const GraphicsPipeline& pipeline) const {
    using PipelineStats::SkipBlocker;
    const auto& regs = liverpool->regs;
    if (PipelineStats::SkipDisabledForSession()) {
        return SkipBlocker::TableFull;
    }
    if (PipelineStats::SkippingOff(liverpool->flip_epoch)) {
        return SkipBlocker::Paused;
    }
    if (!pipeline.SkipEligible()) {
        return SkipBlocker::SideEffects;
    }
    if (liverpool->draw_predicated) {
        return SkipBlocker::Predicated;
    }
    if ((regs.vgt_strmout_config.raw & 0xf) != 0) {
        return SkipBlocker::StreamOut;
    }
    const auto& db = regs.depth_render_control;
    const auto mode = regs.color_control.mode;
    if (db.depth_clear_enable || db.stencil_clear_enable || db.depth_copy || db.stencil_copy ||
        db.resummarize_enable || db.decompress_enable ||
        (mode != AmdGpu::ColorControl::OperationMode::Normal &&
         mode != AmdGpu::ColorControl::OperationMode::Disable)) {
        return SkipBlocker::MetaOp;
    }
    return SkipBlocker::None;
}

bool Rasterizer::SkipUnbuiltDraw(const GraphicsPipeline& pipeline) {
    using PipelineStats::SkipBlocker;
    const u64 epoch = liverpool->flip_epoch;
    auto& skip = pipeline.Skip();
    const bool ready = pipeline.Ready();
    // The usual case: built and not dropped earlier in this frame.
    if (ready && skip.epoch != epoch) {
        if (skip.draws != 0) {
            PipelineStats::RecordSkipEnded(skip.draws);
            LOG_INFO(Render_Vulkan, "Drawing with pipeline {:#x} again after {} skipped draws",
                     std::hash<GraphicsPipelineKey>{}(pipeline.GetGraphicsKey()), skip.draws);
            skip.draws = 0;
        }
        return false;
    }
    if (!ready && PipelineStats::EffectiveCompileMode() !=
                      PipelineStats::CompileMode::AsyncGraphicsSkip) {
        return false;
    }
    if (const auto blocker = SkipBlockerFor(pipeline); blocker != SkipBlocker::None) {
        // Not built: the bind waits for it. Built: draw it now even though earlier draws of
        // this frame were dropped.
        if (!ready) {
            PipelineStats::RecordSkipBlocked(blocker);
        }
        return false;
    }
    const u64 now = SteadyNowNs();
    if (ready && now - pipeline.ReadyNs() >= HoldBuiltNs) {
        return false;
    }
    if (!ready && skip.draws != 0 && now - skip.first_ns >= MaxSkipNs) {
        PipelineStats::RecordSkipBlocked(SkipBlocker::TooLong);
        return false;
    }

    const auto& regs = liverpool->regs;
    const auto& key = pipeline.GetGraphicsKey();
    const auto& db = regs.depth_buffer;
    const auto ds_use = GetDepthStencilUse(regs);
    const bool colors_written =
        regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Disable;
    // Drop only draws into targets that were drawn in a recent earlier frame: those are redrawn
    // every frame, so what a dropped draw leaves out comes back within a few frames. A target
    // drawn for the first time, or only now and then (a shadow map rendered once at level load),
    // would keep the incomplete content until the game happens to redraw it. Looks up existing
    // images only; nothing is created for a draw that may be dropped.
    const auto recurring = [&](VAddr address) {
        bool found = false;
        texture_cache.ForEachImageInRegion(
            address, 1, [&](VideoCore::ImageId, VideoCore::Image& image) {
                found = image.info.guest_address == address &&
                        image.RecurringTarget(epoch, PipelineStats::RecurringTargetFrames);
                return found;
            });
        return found;
    };
    bool targets_recurring = true;
    if (colors_written) {
        for (s32 cb = 0; cb < std::bit_width(key.mrt_mask) && targets_recurring; ++cb) {
            const auto& col_buf = regs.color_buffers[cb];
            if (col_buf && regs.color_target_mask.GetMask(cb) && (key.mrt_mask & (1 << cb))) {
                targets_recurring = recurring(col_buf.Address());
            }
        }
    }
    if (targets_recurring && ((db.DepthValid() && ds_use.depth_written) ||
                              (db.StencilValid() && ds_use.stencil_written))) {
        targets_recurring = recurring(db.DepthValid() ? db.DepthAddress() : db.StencilAddress());
    }
    if (!targets_recurring) {
        if (!ready) {
            PipelineStats::RecordSkipBlocked(SkipBlocker::NewTarget);
        }
        return false;
    }

    // Record what the draw would have written before committing to drop it: the guest ranges
    // of the attachments, from the registers, so later work that reads them is known to read
    // incomplete content.
    bool recorded = true;
    if (colors_written) {
        for (s32 cb = 0; cb < std::bit_width(key.mrt_mask) && recorded; ++cb) {
            const auto& col_buf = regs.color_buffers[cb];
            if (col_buf && regs.color_target_mask.GetMask(cb) && (key.mrt_mask & (1 << cb))) {
                recorded = PipelineStats::RecordSkippedTarget(col_buf.Address(), false, epoch) &&
                           MissingContent::MarkSkipped(
                               col_buf.Address(),
                               u64(col_buf.GetColorSliceSize()) * col_buf.NumSlices(), epoch);
            }
        }
    }
    if (recorded && db.DepthValid() && ds_use.depth_written) {
        recorded = PipelineStats::RecordSkippedTarget(db.DepthAddress(), true, epoch) &&
                   MissingContent::MarkSkipped(
                       db.DepthAddress(), u64(db.GetDepthSliceSize()) * regs.depth_view.NumSlices(),
                       epoch);
    }
    if (recorded && db.StencilValid() && ds_use.stencil_written) {
        // One byte per sample, in the depth plane's tiling.
        const u64 stencil_slice = u64(db.depth_slice.tile_max + 1) * 64 * db.NumSamples();
        recorded = MissingContent::MarkSkipped(db.StencilAddress(),
                                               stencil_slice * regs.depth_view.NumSlices(), epoch);
    }
    if (!recorded) {
        LOG_WARNING(Render_Vulkan, "Skipped-draw target table is full, draws wait for their "
                                   "pipelines for the rest of the session");
        PipelineStats::RecordSkipBlocked(SkipBlocker::TableFull);
        return false;
    }

    const bool first = skip.draws == 0;
    if (first) {
        skip.first_ns = now;
        LOG_INFO(Render_Vulkan, "Skipping draws of graphics pipeline {:#x} until it is built "
                                "(async_graphics_skip, lossy)",
                 std::hash<GraphicsPipelineKey>{}(key));
    }
    skip.epoch = epoch;
    ++skip.draws;
    PipelineStats::RecordSkippedDraw(epoch, ready, first);
    return true;
}

bool Rasterizer::FilterDraw() {
    const auto& regs = liverpool->regs;
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    const auto before_shader =
        VideoCore::MemoryDiagnostics::image_before_shader.load(std::memory_order_acquire);
    if (before_shader && std::ranges::any_of(pipeline->GetStages(), [&](const auto* stage) {
            return stage && stage->pgm_hash == before_shader;
        })) [[unlikely]] {
        texture_cache.PublishImageDiagnostics(before_shader);
    }
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = liverpool->regs;
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    // A depth surface the draw does not use that is smaller than the color target stays
    // unbound: the guest draws the whole color target (see Regs::DepthUnusedAndSmaller).
    const bool depth_dropped =
        VideoCore::UploadDiagnostics::unused_small_depth.load(std::memory_order_relaxed) &&
        regs.DepthUnusedAndSmaller();
    if (depth_dropped) {
        VideoCore::UploadDiagnostics::unused_small_depth_draws.fetch_add(
            1, std::memory_order_relaxed);
    }

    namespace Diag = VideoCore::UploadDiagnostics;
    const u32 memo_mode = Diag::target_memo_mode.load(std::memory_order_relaxed);
    const bool memo_hit = memo_mode != 0 && TargetMemoMatches(key, depth_dropped);
    if (memo_mode != 0) {
        // In verify mode a hit is one the memo would have served.
        (memo_hit ? Diag::target_memo_hits : Diag::target_memo_misses)
            .fetch_add(1, std::memory_order_relaxed);
    }
    if (memo_hit && memo_mode == 1 && ApplyTargetMemo(key)) {
        return;
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = liverpool->last_cb_extent[cb];
        std::construct_at(&desc, col_buf, hint);
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
        // Known before any refresh of this draw (textures bound below, BeginRendering's
        // UpdateImage): a new target in undefined memory skips the guest upload.
        image.usage.render_target = 1u;
    }

    if (!depth_dropped &&
        ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
         (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid()))) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = liverpool->last_db_extent;
        auto& [image_id, desc] = db_desc;
        std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                          htile_address, hint);
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
        image.usage.depth_target = 1u;
    } else {
        db_desc.first = {};
    }

    if (memo_hit) {
        // Verify mode: the memo would have been used; the lookups above must agree with it.
        bool same = target_memo.db.first == db_desc.first &&
                    (!db_desc.first || target_memo.db.second.view_info == db_desc.second.view_info);
        for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
            same &= target_memo.cb[cb].first == cb_descs[cb].first &&
                    (!cb_descs[cb].first ||
                     target_memo.cb[cb].second.view_info == cb_descs[cb].second.view_info);
        }
        if (!same) {
            Diag::memo_mismatches.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_WARNING(Render_Vulkan,
                            "target_memo verify: targets differ (mrt_mask={:#x}, depth {} -> {})",
                            key.mrt_mask, target_memo.db.first.index, db_desc.first.index);
            }
        }
    }
    if (memo_mode != 0) {
        RecordTargetMemo(key, depth_dropped);
    }
}

bool Rasterizer::TargetMemoMatches(const GraphicsPipelineKey& key, bool depth_dropped) const {
    const auto& memo = target_memo;
    if (!memo.valid || memo.mrt_mask != key.mrt_mask || memo.depth_dropped != depth_dropped ||
        memo.regs != liverpool->reg_tracker.Generation(AmdGpu::RegGroup::Targets) ||
        memo.image_set != texture_cache.ImageSetGeneration() ||
        memo.db_extent != liverpool->last_db_extent.raw) {
        return false;
    }
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        if (memo.cb_extents[cb] != liverpool->last_cb_extent[cb].raw) {
            return false;
        }
    }
    return true;
}

bool Rasterizer::ApplyTargetMemo(const GraphicsPipelineKey& key) {
    using VideoCore::TextureCache;
    const s32 num_cb = std::bit_width(key.mrt_mask);
    // FindImage's per-use bookkeeping (usage, last access tick, LRU) once per command buffer, as
    // for cached texture bindings; an image freed since (another thread unmapped it) sends the
    // draw down the full path before anything is bound.
    if (const u64 tick = scheduler.CurrentTick(); target_memo.touched_tick != tick) {
        for (s32 cb = 0; cb < num_cb; ++cb) {
            if (const auto id = target_memo.cb[cb].first;
                id && !texture_cache.TouchFoundImage(id, TextureCache::BindingType::RenderTarget)) {
                return false;
            }
        }
        if (const auto id = target_memo.db.first;
            id && !texture_cache.TouchFoundImage(id, TextureCache::BindingType::DepthTarget)) {
            return false;
        }
        target_memo.touched_tick = tick;
    }
    for (s32 cb = 0; cb < num_cb; ++cb) {
        cb_descs[cb] = target_memo.cb[cb];
        if (const auto id = cb_descs[cb].first) {
            bound_images.emplace_back(id);
            auto& image = texture_cache.GetImage(id);
            image.binding.is_target = 1u;
            image.usage.render_target = 1u;
        }
    }
    db_desc = target_memo.db;
    if (const auto id = db_desc.first) {
        bound_images.emplace_back(id);
        auto& image = texture_cache.GetImage(id);
        image.binding.is_target = 1u;
        image.usage.depth_target = 1u;
    }
    return true;
}

void Rasterizer::RecordTargetMemo(const GraphicsPipelineKey& key, bool depth_dropped) {
    auto& memo = target_memo;
    memo.valid = true;
    memo.touched_tick = scheduler.CurrentTick(); // FindImage just did the bookkeeping
    memo.regs = liverpool->reg_tracker.Generation(AmdGpu::RegGroup::Targets);
    memo.image_set = texture_cache.ImageSetGeneration();
    memo.mrt_mask = key.mrt_mask;
    memo.depth_dropped = depth_dropped;
    memo.db_extent = liverpool->last_db_extent.raw;
    const s32 num_cb = std::bit_width(key.mrt_mask);
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        memo.cb_extents[cb] = cb < num_cb ? liverpool->last_cb_extent[cb].raw : 0;
        memo.cb[cb] = cb < num_cb ? cb_descs[cb] : RenderTargetInfo{};
    }
    memo.db = db_desc;
}

static std::pair<u32, u32> GetDrawOffsets(
    const AmdGpu::Regs& regs, const Shader::Info& info,
    const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (fetch_shader) {
        if (vertex_offset == 0 && fetch_shader->vertex_offset_sgpr != -1) {
            vertex_offset = info.user_data[fetch_shader->vertex_offset_sgpr];
        }
        if (fetch_shader->instance_offset_sgpr != -1) {
            instance_offset = info.user_data[fetch_shader->instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = liverpool->regs.color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, liverpool->last_cb_extent[0]);
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset) {
    Common::Profiler::Scope profile_scope{"Rasterizer.Draw"};
    RENDERER_TRACE;

    scheduler.PopPendingOperations();

    if (!FilterDraw()) {
        return;
    }

    const auto& regs = liverpool->regs;
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline();
    if (!pipeline) {
        if (HostMarkersEnabled())
            InsertDroppedDrawTag(is_indexed, false);
        FrameShape::Record(liverpool->flip_epoch, regs,
                           {.kind = FrameShape::Dropped, .count = regs.num_indices});
        return;
    }

    if (SkippedByShaderHash(*pipeline)) {
        return;
    }
    const bool tracing = AmdGpu::Pm4Trace::Active();
    if (SkipUnbuiltDraw(*pipeline)) {
        if (HostMarkersEnabled())
            InsertDrawTag(pipeline, is_indexed, false, "shadps4.draw.skipped", false);
        if (tracing) {
            AmdGpu::Pm4Trace::BeginAction();
            TraceAction(is_indexed ? AmdGpu::Pm4Trace::ActionKind::DrawIndexed
                                   : AmdGpu::Pm4Trace::ActionKind::Draw,
                        pipeline, nullptr, regs.num_indices, regs.num_instances.NumInstances(),
                        static_cast<u32>(regs.primitive_type), index_offset,
                        is_indexed ? regs.index_base_address.Address() : 0);
            AmdGpu::Pm4Trace::NoteHost(AmdGpu::Pm4Trace::HostEvent::Skipped,
                                       std::hash<GraphicsPipelineKey>{}(pipeline->GetGraphicsKey()),
                                       0, 0, 0, "async_graphics_skip");
        }
        return;
    }
    if (tracing)
        AmdGpu::Pm4Trace::BeginAction();
    // Accesses staged by work outside a draw (HLE copies, dispatches) are not this draw's.
    scheduler.ClearStagedAccess();
    PrepareRenderState(pipeline);
    const MissingContent::ActionScope content_scope{liverpool->flip_epoch};
    std::optional<StreamReadScope> stream_reads{std::in_place, buffer_cache};
    if (!BindResources(pipeline)) {
        const auto [vs, ps] = FrameShape::StageHashes(*pipeline);
        FrameShape::Record(liverpool->flip_epoch, regs,
                           {.a = vs, .b = ps, .kind = FrameShape::Dropped,
                            .count = regs.num_indices});
        return;
    }
    const auto state = BeginRendering(pipeline);
    if (tracing)
        TraceAction(is_indexed ? AmdGpu::Pm4Trace::ActionKind::DrawIndexed
                               : AmdGpu::Pm4Trace::ActionKind::Draw,
                    pipeline, &state, regs.num_indices, regs.num_instances.NumInstances(),
                    static_cast<u32>(regs.primitive_type), index_offset,
                    is_indexed ? regs.index_base_address.Address() : 0);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer(index_offset);
    }
    stream_reads.reset();

    // Buffer hazards are one batched memory barrier; it closes the pass when one is open.
    if (needs_barrier) {
        runtime.FlushBarriers();
    }
    pipeline->BindResources(set_writes, push_data);
    UpdateDynamicState(pipeline, is_indexed);
    const bool began_rendering = scheduler.BeginRendering(state);
    RecordAttachmentDraw(pipeline, began_rendering);
    NoteAttachmentContent(state, began_rendering);
    scheduler.NoteDraw();
    if (HostMarkersEnabled())
        InsertDrawTag(pipeline, is_indexed, false);
    if (VideoCore::UploadDiagnostics::frame_shape.load(std::memory_order_relaxed)) [[unlikely]] {
        const auto [vs, ps] = FrameShape::StageHashes(*pipeline);
        FrameShape::Record(liverpool->flip_epoch, regs,
                           {.a = vs, .b = ps, .kind = FrameShape::Draw, .count = regs.num_indices,
                            .instances = regs.num_instances.NumInstances()},
                           began_rendering);
    }
    if (VideoCore::UploadDiagnostics::draw_pairs.load(std::memory_order_relaxed)) [[unlikely]] {
        const auto [vs, ps] = FrameShape::StageHashes(*pipeline);
        FrameShape::NotePair(liverpool->flip_epoch, regs, vs, ps, regs.num_indices);
    }

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    const auto cmdbuf = scheduler.CommandBuffer();
    pipeline->Bind(cmdbuf, vk::PipelineBindPoint::eGraphics);
    pipeline->ApplyFragmentShadingRate(cmdbuf, shading_settings->GetGuestShadingQuality());
    // Qualcomm 512.676 loses cached dynamic depth state across graphics pipeline binds.
    if (instance.GetDriverID() == vk::DriverId::eQualcommProprietary) {
        const auto& dynamic = scheduler.GetDynamicState();
        cmdbuf.setDepthTestEnable(dynamic.depth_test_enabled);
        cmdbuf.setDepthWriteEnable(dynamic.depth_write_enabled);
        if (dynamic.depth_test_enabled) {
            cmdbuf.setDepthCompareOp(dynamic.depth_compare_op);
        }
    }

    {
        const auto stages = pipeline->GetStages();
        const auto hash = [&](Shader::SwStage stage) {
            const auto* info = stages[u32(stage)];
            return info ? info->pgm_hash : u64{};
        };
        const GpuZoneScope draw_timing{
            scheduler, GpuProfiler::Stage::Draw,
            Scheduler::RegisterDrawTiming(hash(Shader::SwStage::Vertex),
                                          hash(Shader::SwStage::Fragment), regs.num_indices,
                                          regs.num_instances.NumInstances(), is_indexed, false,
                                          pipeline->UsesSoftwareInterpolation())};
        if (is_indexed) {
            cmdbuf.drawIndexed(regs.num_indices, regs.num_instances.NumInstances(), 0,
                               s32(vertex_offset), instance_offset);
        } else {
            cmdbuf.draw(regs.num_indices, regs.num_instances.NumInstances(), vertex_offset,
                        instance_offset);
        }
    }
    DebugState.IncDrawCall();
    if (const auto& diag = instance.Diagnostics())
        diag->Advance(Core::Diagnostics::AdvanceSignal::HostDraw, Core::Diagnostics::DiagnosticNowNs());
    if (!VbWatch::entries.empty()) [[unlikely]] {
        const auto [vs, ps] = FrameShape::StageHashes(*pipeline);
        VbWatch::Verify(vs, ps, liverpool->flip_epoch);
    }

    if (VideoCore::Replay::Detail::draw_hashes.load(std::memory_order_relaxed)) [[unlikely]] {
        const auto stages = pipeline->GetStages();
        const auto* vs = stages[u32(Shader::SwStage::Vertex)];
        const auto* fs = stages[u32(Shader::SwStage::Fragment)];
        VideoCore::Replay::AfterDraw("draw", vs ? vs->pgm_hash : 0, fs ? fs->pgm_hash : 0);
    }
    ResetBindings(false);
    MaybeStreamSubmit();
}

void Rasterizer::MaybeStreamSubmit() {
    const u32 threshold =
        VideoCore::UploadDiagnostics::stream_submit_draws.load(std::memory_order_relaxed);
    if (threshold == 0) {
        return;
    }
    const u64 tick = scheduler.CurrentTick();
    if (tick != stream_tick) {
        stream_tick = tick;
        stream_draws = 0;
    }
    // Checked every 16 draws past the threshold: reading the timeline is not free.
    if (++stream_draws < threshold || (stream_draws - threshold) % 16 != 0) {
        return;
    }
    // Only while the GPU has run out of earlier work: it then starts on these draws at once
    // instead of after the whole submission is translated. While it is busy the command buffer
    // keeps growing, so few passes are split by these submits.
    if (!scheduler.IsFree(tick - 1)) {
        return;
    }
    Flush();
    VideoCore::UploadDiagnostics::stream_submits.fetch_add(1, std::memory_order_relaxed);
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    Common::Profiler::Scope profile_scope{"Rasterizer.Draw"};

    scheduler.PopPendingOperations();

    if (!FilterDraw()) {
        return;
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        if (HostMarkersEnabled())
            InsertDroppedDrawTag(is_indexed, true);
        return;
    }
    if (SkippedByShaderHash(*pipeline)) {
        return;
    }

    const bool tracing = AmdGpu::Pm4Trace::Active();
    if (tracing)
        AmdGpu::Pm4Trace::BeginAction();
    scheduler.ClearStagedAccess();
    PrepareRenderState(pipeline);
    const MissingContent::ActionScope content_scope{liverpool->flip_epoch};
    MissingContent::CheckEscape(MissingContent::Escape::Indirect, arg_address + offset,
                                u64(stride) * max_count);
    if (count_address != 0) {
        MissingContent::CheckEscape(MissingContent::Escape::Indirect, count_address, 4);
    }
    if (!BindResources(pipeline)) {
        return;
    }
    const auto state = BeginRendering(pipeline);
    if (tracing)
        TraceAction(is_indexed ? AmdGpu::Pm4Trace::ActionKind::DrawIndexedIndirect
                               : AmdGpu::Pm4Trace::ActionKind::DrawIndirect,
                    pipeline, &state, max_count, stride, offset,
                    static_cast<u32>(liverpool->regs.primitive_type), arg_address);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer();
    }

    const auto [buffer, base] =
        buffer_cache.ObtainBuffer(arg_address + offset, stride * max_count, false);
    TrackRead(buffer, base, stride * max_count);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        TrackRead(count_buffer, count_offset, 4);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    pipeline->BindResources(set_writes, push_data);
    UpdateDynamicState(pipeline, is_indexed);
    const bool began_rendering = scheduler.BeginRendering(state);
    RecordAttachmentDraw(pipeline, began_rendering);
    NoteAttachmentContent(state, began_rendering);
    scheduler.NoteDraw();
    if (HostMarkersEnabled())
        InsertDrawTag(pipeline, is_indexed, true);
    if (VideoCore::UploadDiagnostics::frame_shape.load(std::memory_order_relaxed)) [[unlikely]] {
        const auto [vs, ps] = FrameShape::StageHashes(*pipeline);
        FrameShape::Record(liverpool->flip_epoch, liverpool->regs,
                           {.a = vs, .b = ps, .kind = FrameShape::Draw, .count = max_count,
                            .instances = 0xffffffffu},
                           began_rendering);
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    pipeline->Bind(cmdbuf, vk::PipelineBindPoint::eGraphics);
    pipeline->ApplyFragmentShadingRate(cmdbuf, shading_settings->GetGuestShadingQuality());
    // Qualcomm 512.676 loses cached dynamic depth state across graphics pipeline binds.
    if (instance.GetDriverID() == vk::DriverId::eQualcommProprietary) {
        const auto& dynamic = scheduler.GetDynamicState();
        cmdbuf.setDepthTestEnable(dynamic.depth_test_enabled);
        cmdbuf.setDepthWriteEnable(dynamic.depth_write_enabled);
        if (dynamic.depth_test_enabled) {
            cmdbuf.setDepthCompareOp(dynamic.depth_compare_op);
        }
    }

    {
        const auto stages = pipeline->GetStages();
        const auto hash = [&](Shader::SwStage stage) {
            const auto* info = stages[u32(stage)];
            return info ? info->pgm_hash : u64{};
        };
        const GpuZoneScope draw_timing{
            scheduler, GpuProfiler::Stage::Draw,
            Scheduler::RegisterDrawTiming(hash(Shader::SwStage::Vertex),
                                          hash(Shader::SwStage::Fragment), max_count, 0, is_indexed,
                                          true, pipeline->UsesSoftwareInterpolation())};
        if (is_indexed) {
            ASSERT(sizeof(VkDrawIndexedIndirectCommand) == stride);

            if (count_address != 0) {
                cmdbuf.drawIndexedIndirectCount(buffer->Handle(), base, count_buffer->Handle(),
                                                count_offset, max_count, stride);
            } else {
                cmdbuf.drawIndexedIndirect(buffer->Handle(), base, max_count, stride);
            }
            DebugState.IncDrawCall();
            if (const auto& diag = instance.Diagnostics())
                diag->Advance(Core::Diagnostics::AdvanceSignal::HostDraw,
                              Core::Diagnostics::DiagnosticNowNs());
        } else {
            ASSERT(sizeof(VkDrawIndirectCommand) == stride);

            if (count_address != 0) {
                cmdbuf.drawIndirectCount(buffer->Handle(), base, count_buffer->Handle(),
                                         count_offset, max_count, stride);
            } else {
                cmdbuf.drawIndirect(buffer->Handle(), base, max_count, stride);
            }
            DebugState.IncDrawCall();
            if (const auto& diag = instance.Diagnostics())
                diag->Advance(Core::Diagnostics::AdvanceSignal::HostDraw,
                              Core::Diagnostics::DiagnosticNowNs());
        }
    }
    if (!VbWatch::entries.empty()) [[unlikely]] {
        const auto [vs, ps] = FrameShape::StageHashes(*pipeline);
        VbWatch::Verify(vs, ps, liverpool->flip_epoch);
    }
    if (VideoCore::Replay::Detail::draw_hashes.load(std::memory_order_relaxed)) [[unlikely]] {
        const auto stages = pipeline->GetStages();
        const auto* vs = stages[u32(Shader::SwStage::Vertex)];
        const auto* fs = stages[u32(Shader::SwStage::Fragment)];
        VideoCore::Replay::AfterDraw("draw_indirect", vs ? vs->pgm_hash : 0,
                                     fs ? fs->pgm_hash : 0);
    }
    ResetBindings(false);
}

GpuBreadcrumbs::Context Rasterizer::BreadcrumbContext() const {
    const auto& diag = liverpool->dispatch_diag;
    return {diag.queue, diag.predicated, diag.predication_dw1, diag.predication_dw2,
            diag.predications};
}

void Rasterizer::DispatchDirect() {
    Common::Profiler::Scope profile_scope{"Rasterizer.Dispatch"};
    RENDERER_TRACE;

    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->GetCsRegs();
    // The shader is translated, but its pipeline is only created once no HLE path replaces the
    // dispatch: replaced dispatches (fills, copies) never pay for a driver compile.
    const Shader::Info* cs_info = pipeline_cache.PrepareComputeProgram();
    if (!cs_info) {
        return;
    }

    const auto& cs = *cs_info;
    // HLE replacements (copies, fills, clears) are this action too.
    const MissingContent::ActionScope content_scope{liverpool->flip_epoch};
    const bool tracing = AmdGpu::Pm4Trace::Active();
    if (tracing) {
        AmdGpu::Pm4Trace::BeginAction();
        TraceAction(AmdGpu::Pm4Trace::ActionKind::Dispatch, std::span{&cs_info, 1}, nullptr,
                    cs_program.dim_x, cs_program.dim_y, cs_program.dim_z, 0, 0);
    }
    if (VideoCore::UploadDiagnostics::armed.load(std::memory_order_relaxed)) {
        NoteDispatchDiagnostics(cs, cs_program, false);
    }
    if (HostMarkersEnabled()) {
        InsertDispatchTag(cs, cs_program, false);
    }
    if (ExecuteShaderHLE(cs, liverpool->regs, cs_program, *this)) {
        if (tracing)
            AmdGpu::Pm4Trace::NoteHost(AmdGpu::Pm4Trace::HostEvent::Replaced, 0, 0, 0, 0,
                                       "copy-shader HLE");
        FrameShape::Record(liverpool->flip_epoch, liverpool->regs,
                           {.a = cs.pgm_hash, .kind = FrameShape::Replaced});
        return;
    }
    if (TryComputeRawImageCopy(cs, cs_program)) {
        if (HostMarkersEnabled())
            scheduler.Label("shadps4.dispatch.replaced by=raw-image-copy");
        if (tracing)
            AmdGpu::Pm4Trace::NoteHost(AmdGpu::Pm4Trace::HostEvent::Replaced, 0, 0, 0, 0,
                                       "raw image copy");
        FrameShape::Record(liverpool->flip_epoch, liverpool->regs,
                           {.a = cs.pgm_hash, .kind = FrameShape::Replaced});
        return;
    }
    if (TryComputeImageFill(cs, cs_program) || TryComputeConstantFill(cs, cs_program)) {
        if (HostMarkersEnabled())
            scheduler.Label("shadps4.dispatch.replaced by=image-fill-clear");
        if (tracing)
            AmdGpu::Pm4Trace::NoteHost(AmdGpu::Pm4Trace::HostEvent::Replaced, 0, 0, 0, 0,
                                       "image fill clear");
        FrameShape::Record(liverpool->flip_epoch, liverpool->regs,
                           {.a = cs.pgm_hash, .kind = FrameShape::Replaced});
        return;
    }
    if (TryComputeImageStoreFill(cs, cs_program)) {
        if (HostMarkersEnabled())
            scheduler.Label("shadps4.dispatch.replaced by=image-store-fill-clear");
        if (tracing)
            AmdGpu::Pm4Trace::NoteHost(AmdGpu::Pm4Trace::HostEvent::Replaced, 0, 0, 0, 0,
                                       "image store fill clear");
        FrameShape::Record(liverpool->flip_epoch, liverpool->regs,
                           {.a = cs.pgm_hash, .kind = FrameShape::Replaced});
        return;
    }

    const ComputePipeline* pipeline = pipeline_cache.GetPreparedComputePipeline();
    if (!pipeline) {
        return;
    }
    if (!BindResources(pipeline)) {
        return;
    }

    scheduler.EndRendering(Vulkan::RenderBreak::Dispatch);
    if (VideoCore::UploadDiagnostics::full_barriers.load(std::memory_order_relaxed)) [[unlikely]]
        scheduler.FullBarrier();
    if (needs_barrier) {
        runtime.FlushBarriers();
    }
    GpuZoneScope gpu_zone{scheduler, GpuProfiler::Stage::Dispatch,
                          Scheduler::RegisterDispatchTiming(cs.pgm_hash, cs_program.dim_x,
                                                            cs_program.dim_y, cs_program.dim_z,
                                                            false, cs.uses_ordered_count)};
    const bool ordered_batch = cs.uses_ordered_count &&
        VideoCore::UploadDiagnostics::ordered_batch.load(std::memory_order_relaxed);
    if (cs.uses_ordered_count) {
        push_data.xoffset = std::bit_cast<float>(cs_program.dim_x);
        push_data.yoffset = std::bit_cast<float>(cs_program.dim_y);
        push_data.xscale = std::bit_cast<float>(cs_program.dim_z);
        push_data.yscale = std::bit_cast<float>(u32(ordered_batch));
    }
    pipeline->BindResources(set_writes, push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    pipeline->Bind(cmdbuf, vk::PipelineBindPoint::eCompute);
    if (breadcrumbs) {
        breadcrumbs->BeforeDispatch(cmdbuf, cs.pgm_hash, cs_program.dim_x, cs_program.dim_y,
                                    cs_program.dim_z, false, BreadcrumbContext());
    }
    if (ordered_batch) {
        cmdbuf.dispatch(1, 1, 1);
    } else if (cs.uses_ordered_count) {
        DispatchOrderedGroups(cmdbuf, cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    } else {
        cmdbuf.dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    }
    if (VideoCore::UploadDiagnostics::full_barriers.load(std::memory_order_relaxed)) [[unlikely]]
        scheduler.FullBarrier();
    if (breadcrumbs) {
        breadcrumbs->AfterDispatch(cmdbuf);
    }
    DebugState.IncDispatch();
    FrameShape::Record(liverpool->flip_epoch, liverpool->regs,
                       {.a = cs.pgm_hash, .kind = FrameShape::Dispatch, .count = cs_program.dim_x,
                        .instances = cs_program.dim_y});
    if (const auto& diag = instance.Diagnostics())
        diag->Advance(Core::Diagnostics::AdvanceSignal::HostDraw, Core::Diagnostics::DiagnosticNowNs());

    VideoCore::Replay::AfterDraw("dispatch", cs.pgm_hash, 0);
    ResetBindings(true);
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    Common::Profiler::Scope profile_scope{"Rasterizer.Dispatch"};
    RENDERER_TRACE;

    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }
    const bool ordered = pipeline->GetStage(Shader::SwStage::Compute).uses_ordered_count;
    std::array<u32, 3> ordered_counts{};
    if (ordered) {
        // Indirect counts may be GPU-written. Resolve through the normal coherency path
        // before acquiring any bindings/command buffer that a download can invalidate.
        ASSERT(size >= sizeof(ordered_counts));
        [[maybe_unused]] const auto source =
            buffer_cache.ObtainResidentBuffer(address + offset, sizeof(ordered_counts), false);
        buffer_cache.ReadMemory(address + offset, sizeof(ordered_counts));
        std::memcpy(ordered_counts.data(), reinterpret_cast<const void*>(address + offset),
                    sizeof(ordered_counts));
        const auto limits = instance.GetPhysicalDevice().getProperties().limits;
        for (u32 axis = 0; axis < 3; ++axis) {
            ASSERT_MSG(ordered_counts[axis] <= limits.maxComputeWorkGroupCount[axis],
                       "Ordered indirect dispatch exceeds axis {} limit: {}", axis,
                       ordered_counts[axis]);
        }
    }
    const MissingContent::ActionScope content_scope{liverpool->flip_epoch};
    MissingContent::CheckEscape(MissingContent::Escape::Indirect, address + offset, size);

    if (AmdGpu::Pm4Trace::Active()) {
        AmdGpu::Pm4Trace::BeginAction();
        TraceAction(AmdGpu::Pm4Trace::ActionKind::DispatchIndirect, pipeline, nullptr, 0, 0, 0,
                    size, address + offset);
    }
    if (VideoCore::UploadDiagnostics::armed.load(std::memory_order_relaxed)) {
        NoteDispatchDiagnostics(pipeline->GetStage(Shader::SwStage::Compute), cs_program,
                                true);
    }
    if (HostMarkersEnabled()) {
        InsertDispatchTag(pipeline->GetStage(Shader::SwStage::Compute), cs_program, true);
    }
    if (!BindResources(pipeline)) {
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    TrackRead(buffer, base, size);

    scheduler.EndRendering(Vulkan::RenderBreak::Dispatch);
    if (VideoCore::UploadDiagnostics::full_barriers.load(std::memory_order_relaxed)) [[unlikely]]
        scheduler.FullBarrier();
    if (needs_barrier) {
        runtime.FlushBarriers();
    }
    GpuZoneScope gpu_zone{scheduler, GpuProfiler::Stage::Dispatch,
                          Scheduler::RegisterDispatchTiming(
                              pipeline->GetStage(Shader::SwStage::Compute).pgm_hash,
                              ordered_counts[0], ordered_counts[1], ordered_counts[2], true,
                              ordered)};
    pipeline->BindResources(set_writes, push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    pipeline->Bind(cmdbuf, vk::PipelineBindPoint::eCompute);
    if (breadcrumbs) {
        breadcrumbs->BeforeDispatch(cmdbuf,
                                    pipeline->GetStage(Shader::SwStage::Compute).pgm_hash, 0, 0,
                                    0, true, BreadcrumbContext());
    }
    if (ordered) {
        push_data.xoffset = std::bit_cast<float>(ordered_counts[0]);
        push_data.yoffset = std::bit_cast<float>(ordered_counts[1]);
        push_data.xscale = std::bit_cast<float>(ordered_counts[2]);
        const bool batch = VideoCore::UploadDiagnostics::ordered_batch.load(std::memory_order_relaxed);
        push_data.yscale = std::bit_cast<float>(u32(batch));
        pipeline->BindResources(set_writes, push_data);
        if (batch)
            cmdbuf.dispatch(1, 1, 1);
        else
            DispatchOrderedGroups(cmdbuf, ordered_counts[0], ordered_counts[1], ordered_counts[2]);
    } else {
        cmdbuf.dispatchIndirect(buffer->Handle(), base);
    }
    if (VideoCore::UploadDiagnostics::full_barriers.load(std::memory_order_relaxed)) [[unlikely]]
        scheduler.FullBarrier();
    if (breadcrumbs) {
        breadcrumbs->AfterDispatch(cmdbuf);
    }
    DebugState.IncDispatch();
    if (const auto& diag = instance.Diagnostics())
        diag->Advance(Core::Diagnostics::AdvanceSignal::HostDraw, Core::Diagnostics::DiagnosticNowNs());

    ResetBindings(true);
}

u64 Rasterizer::Flush() {
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    if (fault_process_pending) {
        fault_process_pending = false;
        buffer_cache.ProcessFaultBuffer();
    }
    // Write-backs still queued at the end of a submission (Liverpool::QueueSubmitWritebacks
    // defers them when allowed) wait for the GPU here.
    if (texture_cache.ProcessDownloadImages() != 0) {
        VideoCore::UploadDiagnostics::sync_writeback_submits.fetch_add(1,
                                                                       std::memory_order_relaxed);
    }
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

void Rasterizer::NoteAttachmentContent(const RenderState& state, bool began_rendering) {
    if (!MissingContent::TrackingAction()) {
        return;
    }
    const auto& regs = liverpool->regs;
    // A clear load replaces the whole attachment only when this draw began the pass and the
    // render area is the image's full single level and layer.
    const auto clears_whole = [&](const VideoCore::Image& image) {
        const auto extent = image.HostExtent(0);
        const bool whole = began_rendering && image.info.resources.levels == 1 &&
                           image.info.resources.layers == 1 && extent.width == state.width &&
                           extent.height == state.height;
        static u32 logged{};
        if (!whole && logged < 16) {
            ++logged;
            LOG_INFO(Render_Vulkan,
                     "Missing content: clear of {:#x} is not a whole overwrite (began {}, levels "
                     "{}, layers {}, image {}x{}, render area {}x{})",
                     image.info.guest_address, began_rendering, image.info.resources.levels,
                     image.info.resources.layers, extent.width, extent.height, state.width,
                     state.height);
        }
        return whole;
    };
    for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
        const auto image_id = cb_descs[cb].first;
        if (!image_id) {
            continue;
        }
        const auto& image = texture_cache.GetImage(image_id);
        const VAddr address = image.info.guest_address;
        const u64 size = image.info.guest_size;
        if (state.color_attachments[cb].is_clear && clears_whole(image)) {
            MissingContent::Overwrite(address, size);
            continue;
        }
        if (regs.blend_control[cb].enable && !regs.color_buffers[cb].info.blend_bypass) {
            MissingContent::Read(address, size);
        }
        MissingContent::Write(address, size);
    }
    if (const auto image_id = db_desc.first; image_id) {
        const auto& image = texture_cache.GetImage(image_id);
        const auto& ds = state.depth_stencil_attachment;
        const auto use = GetDepthStencilUse(regs);
        // Depth and stencil are separate planes; a depth or stencil test reads its plane, so what
        // the draw writes depends on it.
        const auto plane = [&](VAddr address, u64 size, bool cleared, bool tested, bool written) {
            if (cleared && clears_whole(image)) {
                MissingContent::Overwrite(address, size);
                return;
            }
            if (tested) {
                MissingContent::Read(address, size);
            }
            if (written) {
                MissingContent::Write(address, size);
            }
        };
        if (ds.has_depth) {
            plane(image.info.guest_address, image.info.guest_size, ds.depth_clear,
                  use.depth_tested, use.depth_written);
        }
        if (ds.has_stencil && image.info.stencil_addr) {
            plane(image.info.stencil_addr, image.info.stencil_size, ds.stencil_clear,
                  use.stencil_tested, use.stencil_written);
        }
    }
}

void Rasterizer::RecordAttachmentDraw(const GraphicsPipeline* pipeline, bool began_rendering) {
    boost::container::small_vector<VideoCore::ImageId, 9> attachments;
    for (u32 i = 0; i < std::bit_width(pipeline->GetGraphicsKey().mrt_mask); ++i)
        if (cb_descs[i].first) attachments.push_back(cb_descs[i].first);
    if (db_desc.first) attachments.push_back(db_desc.first);
    u64 fragment_hash{};
    for (const auto* stage : pipeline->GetStages())
        if (stage && stage->sw_stage == Shader::SwStage::Fragment)
            fragment_hash = stage->pgm_hash;
    texture_cache.RecordAttachmentDraw(attachments, fragment_hash, render_scale_eighths != 8,
                                      began_rendering,
                                      began_rendering && scheduler.LastBeginResumed());
}

// `upload_diag sharp_watch on`: every buffer V# and image T# a draw or dispatch binds whose base
// is not mapped guest memory, with the shader, the binding and the raw descriptor words. Wrong
// descriptor data read from guest memory points at unmapped space more often than not.
void Rasterizer::CheckSharps(const Pipeline& pipeline) {
    static std::atomic<u32> reports{};
    static std::atomic<u64> bad{};
    for (const auto* stage : pipeline.GetStages()) {
        if (!stage) continue;
        const auto report = [&](const char* kind, u32 index, VAddr base, u64 size,
                                std::span<const u32> raw) {
            bad.fetch_add(1, std::memory_order_relaxed);
            if (reports.fetch_add(1, std::memory_order_relaxed) >= 256) return;
            std::string words, ud;
            for (const u32 w : raw) words += fmt::format(" {:08x}", w);
            for (u32 i = 0; i < 16; ++i) ud += fmt::format(" {:08x}", stage->user_data[i]);
            LOG_WARNING(Render_Vulkan,
                        "sharp_watch: {} {} #{} base={:#x} size={:#x} epoch={} t={} {} {:#x} "
                        "raw:{} ud:{}",
                        reports.load(std::memory_order_relaxed), kind, index, base, size,
                        liverpool->flip_epoch, FrameShape::NowUs(),
                        magic_enum::enum_name(stage->sw_stage), stage->pgm_hash, words, ud);
        };
        for (u32 i = 0; i < stage->buffers.size(); ++i) {
            const auto& desc = stage->buffers[i];
            if (desc.IsSpecial()) continue;
            const auto sharp = desc.GetSharp(*stage);
            const VAddr base = sharp.base_address;
            if (!base || !sharp.GetSize()) continue;
            if (!memory->IsValidMapping(base, 1)) {
                std::array<u32, 4> raw{};
                std::memcpy(raw.data(), &sharp, sizeof(raw));
                report("buffer", i, base, sharp.GetSize(), raw);
            }
        }
        for (u32 i = 0; i < stage->images.size(); ++i) {
            const auto sharp = stage->images[i].GetSharp(*stage);
            const VAddr base = sharp.Address();
            if (!base || sharp.GetDataFmt() == AmdGpu::DataFormat::FormatInvalid) continue;
            if (!memory->IsValidMapping(base, 1)) {
                std::array<u32, 8> raw{};
                std::memcpy(raw.data(), &sharp, std::min(sizeof(raw), sizeof(sharp)));
                report("image", i, base, 0, raw);
            }
        }
    }
}

// `upload_diag cb_dump`: bounded prefixes of buffers and the exact flattened constants
// bound by matching draws. Ordinary buffers are read from guest memory, not GPU storage.
void Rasterizer::DumpBoundBuffers(const Pipeline& pipeline) {
    using namespace VideoCore::UploadDiagnostics;
    const u64 wanted = cb_dump_hash.load(std::memory_order_relaxed);
    const auto stages = pipeline.GetStages();
    if (std::ranges::none_of(
            stages, [&](const auto* stage) { return stage && stage->pgm_hash == wanted; }) ||
        cb_dump_left.fetch_sub(1, std::memory_order_relaxed) <= 0) {
        return;
    }
    for (const auto* stage : stages) {
        if (!stage)
            continue;
        const u32 flat_words =
            std::min<u32>(stage->flattened_ud_buf.size(),
                          cb_dump_bytes.load(std::memory_order_relaxed) / sizeof(u32));
        for (u32 offset = 0; offset < flat_words; offset += 16) {
            std::string hex;
            for (u32 w = offset; w < std::min(offset + 16, flat_words); ++w) {
                hex += fmt::format(" {:08x}", stage->flattened_ud_buf[w]);
            }
            LOG_INFO(Render_Vulkan, "cb_dump {:#x} {} stage={:#x} flat @{:#x}:{}", wanted,
                     magic_enum::enum_name(stage->sw_stage), stage->pgm_hash, offset * sizeof(u32),
                     hex);
        }
        for (u32 i = 0; i < stage->buffers.size(); ++i) {
            const auto& desc = stage->buffers[i];
            if (desc.IsSpecial())
                continue;
            const auto buffer = desc.GetSharp(*stage);
            const u32 total =
                std::min<u32>(buffer.GetSize(), cb_dump_bytes.load(std::memory_order_relaxed));
            for (u32 offset = 0; offset < total; offset += 64) {
                std::array<u32, 16> words{};
                const u32 bytes = std::min<u32>(total - offset, sizeof(words));
                const bool read = memory->TryReadSrtMemory(buffer.base_address + offset,
                                                           words.data(), bytes);
                std::string hex, floats;
                for (u32 w = 0; w < bytes / 4; ++w) {
                    hex += fmt::format(" {:08x}", words[w]);
                    floats += fmt::format(" {:g}", std::bit_cast<f32>(words[w]));
                }
                LOG_INFO(Render_Vulkan, "cb_dump {:#x} {} buf{} {:#x}+{:#x} @{:#x}{}:{} |{}",
                         wanted, magic_enum::enum_name(stage->sw_stage), i,
                         u64(buffer.base_address), buffer.GetSize(), offset,
                         read ? "" : " unreadable", hex, floats);
            }
        }
    }
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    Common::Profiler::FineScope profile_scope{"Rasterizer.BindResources"};
    const StreamReadScope stream_reads{buffer_cache};
    // A loading frame can issue thousands of draws before TickFrame. Allow requested
    // allocation snapshots there too, without waiting for the frame or GPU to finish.
    texture_cache.PublishMemoryDiagnostics();
    if (VideoCore::UploadDiagnostics::armed.load(std::memory_order_relaxed)) {
        // Names this action in the upload diagnostics of the images it refreshes or writes:
        // the compute shader, else the pixel shader, else the vertex shader.
        const auto stages = pipeline->GetStages();
        const Shader::Info* named = pipeline->IsCompute()
                                        ? stages[0]
                                        : stages[u32(Shader::SwStage::Fragment)]
                                              ? stages[u32(Shader::SwStage::Fragment)]
                                              : stages[u32(Shader::SwStage::Vertex)];
        VideoCore::UploadDiagnostics::current_action.store(named ? named->pgm_hash : 0,
                                                           std::memory_order_relaxed);
        VideoCore::UploadDiagnostics::current_action_dispatch.store(pipeline->IsCompute(),
                                                                    std::memory_order_relaxed);
    }
    if (VideoCore::UploadDiagnostics::cb_dump_left.load(std::memory_order_relaxed) > 0) [[unlikely]] {
        DumpBoundBuffers(*pipeline);
    }
    if (VideoCore::UploadDiagnostics::sharp_watch.load(std::memory_order_relaxed)) [[unlikely]] {
        CheckSharps(*pipeline);
    }
    if (VideoCore::UploadDiagnostics::tiny_writeback_dump.load(std::memory_order_relaxed))
        [[unlikely]] {
        std::string hashes;
        for (const auto* stage : pipeline->GetStages()) {
            if (stage) {
                hashes += fmt::format(" {}:{:#x}", static_cast<u32>(stage->sw_stage), stage->pgm_hash);
            }
        }
        texture_cache.TinyTrace(fmt::format("action{}", hashes));
    }
    const char* replaced = nullptr;
    {
        Common::Profiler::FineScope hle_scope{"Bind.HleCheck"};
        replaced = IsComputeImageCopy(pipeline)    ? "compute image copy"
                   : IsComputeMetaClear(pipeline)  ? "compute meta clear"
                   : IsComputeImageClear(pipeline) ? "compute image clear"
                                                   : nullptr;
    }
    if (replaced) {
        if (AmdGpu::Pm4Trace::Active())
            AmdGpu::Pm4Trace::NoteHost(AmdGpu::Pm4Trace::HostEvent::Replaced, 0, 0, 0, 0, replaced);
        return false;
    }

    set_write_index = 0;
    set_writes.clear();
    buffer_infos.clear();
    image_infos.clear();

    bool uses_dma = false;
    bool dma_unbounded = false;
    boost::container::small_vector<VideoCore::BufferCache::DmaRange, 16> dma_ranges;
    render_scale_eighths = 8;
    if (instance.ScalePolicy().ShaderMapping()) {
        Common::Profiler::FineScope scale_scope{"Bind.ScaleCheck"};
        // Resolve unsafe uses before producing any descriptor. This includes uses
        // in a later shader stage of the same draw, not only the first binding.
        u32 descriptor = 0;
        bool fragment_buffer_writes = false, fragment_image_writes = false;
        const bool scalable_storage_writes = instance.ScalePolicy().scaled_storage;
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) continue;
            descriptor += stage->buffers.size();
            if (stage->sw_stage == Shader::SwStage::Fragment) {
                fragment_buffer_writes |= std::ranges::any_of(stage->buffers,
                    [](const auto& buffer) { return buffer.is_written && !buffer.IsSpecial(); });
                fragment_image_writes |= std::ranges::any_of(stage->images,
                    [](const auto& image) { return image.is_written; });
            }
            for (const auto& resource : stage->images) {
                const auto sharp = resource.GetSharp(*stage);
                const bool scalable_write = scalable_storage_writes &&
                    ScalableStorageWrite(*stage, resource, sharp, descriptor);
                const bool unsafe = (resource.is_written && !scalable_write) || resource.is_atomic ||
                    resource.requires_native_scale ||
                    resource.post_op == Shader::SharpFetchPostOp::ConvertCubeTo2DArray ||
                    descriptor >= Shader::PushData::MaxScaledBinding ||
                    AmdGpu::IsInteger(sharp.GetNumberFmt());
                if (unsafe && sharp.Address() &&
                    sharp.GetDataFmt() != AmdGpu::DataFormat::FormatInvalid &&
                    memory->IsValidGpuMapping(sharp.Address(), 0)) {
                    VideoCore::TextureCache::ImageDesc desc{sharp, resource};
                    auto id = texture_cache.FindImage(desc);
                    auto& image = texture_cache.GetImage(id);
                    // Distinct literals: the plan keeps the first trigger for diagnostics.
                    const char* reason =
                        resource.is_written ? "exact shader data access: written" :
                        resource.is_atomic ? "exact shader data access: atomic" :
                        resource.requires_native_scale ? "exact shader data access: requires native" :
                        resource.post_op == Shader::SharpFetchPostOp::ConvertCubeTo2DArray
                            ? "exact shader data access: cube as 2D array" :
                        descriptor >= Shader::PushData::MaxScaledBinding
                            ? "exact shader data access: binding beyond scale table" :
                        "exact shader data access: integer format";
                    // The promotion is one-way; name the shader that caused it.
                    if (image.ScalePlan().domain != VideoCore::ScaleDomain::NativeRequired) {
                        static std::atomic<u32> reports{};
                        if (reports.fetch_add(1, std::memory_order_relaxed) < 64)
                            LOG_INFO(Render_Vulkan,
                                     "Internal scale: {} shader {:#x} pins image {:#x} native: {}",
                                     magic_enum::enum_name(stage->sw_stage), stage->pgm_hash,
                                     sharp.Address(), reason);
                    }
                    image.ForceNative(reason);
                }
                descriptor += resource.NumBindings(*stage);
            }
            descriptor += stage->samplers.size();
        }
        if (!pipeline->IsCompute()) {
            const auto* graphics = static_cast<const GraphicsPipeline*>(pipeline);
            const auto count = std::bit_width(graphics->GetGraphicsKey().mrt_mask);
            // Storage-image writes always pin the pass native. Storage-buffer writes do
            // too unless the diagnostic knob accepts fragment-count-dependent contents.
            const bool side_effects = fragment_image_writes ||
                (fragment_buffer_writes && !instance.ScalePolicy().scale_side_effect_passes);
            u32 causes = side_effects ? VideoCore::NativePassSideEffects : 0u;
            for (u32 i = 0; i < count; ++i)
                if (graphics->GetGraphicsKey().color_samples[i] > 1) causes |= VideoCore::NativePassMsaa;
            bool has_attachment = false, any_scaled = false;
            u32 attachment_scale = 0;
            VideoCore::ImageId native_attachment{};
            u32 native_index = 0, index = 0;
            const auto inspect = [&](const auto& target) {
                ++index;
                if (!target.first) return;
                has_attachment = true;
                const auto actual = texture_cache.GetImage(target.first).ScaleEighths();
                if (actual == 8) {
                    causes |= VideoCore::NativePassAttachment;
                    if (!native_attachment) { native_attachment = target.first; native_index = index; }
                } else {
                    any_scaled = true;
                }
                if (attachment_scale && attachment_scale != actual) causes |= VideoCore::NativePassMismatch;
                attachment_scale = actual;
            };
            for (u32 i = 0; i < count; ++i) inspect(cb_descs[i]);
            inspect(db_desc);
            if (causes) {
                if (any_scaled) {
                    // A scaled attachment is about to be promoted: attribute the cause.
                    // This branch is rare (one-way promotions), so the set lookup and
                    // the once-per-pipeline log stay off the per-draw fast path.
                    texture_cache.RecordNativePassCause(causes);
                    if (native_pass_logged.insert(graphics).second) {
                        u64 fragment_hash{};
                        for (const auto* stage : pipeline->GetStages())
                            if (stage && stage->sw_stage == Shader::SwStage::Fragment)
                                fragment_hash = stage->pgm_hash;
                        std::string native_desc = "none";
                        if (native_attachment) {
                            const auto& native = texture_cache.GetImage(native_attachment);
                            native_desc = fmt::format(
                                "{}[{}] {}x{} {} {:#x} mask={:#x}",
                                VideoCore::ScaleReasonName(native.ScalePlan().reason),
                                native_index > count ? "depth" : std::to_string(native_index - 1),
                                native.info.size.width, native.info.size.height,
                                vk::to_string(native.info.pixel_format), native.info.guest_address,
                                native.ScalePlan().native_reason_mask);
                        }
                        LOG_INFO(Render_Vulkan,
                                 "Internal scale: native pass fs={:#x} attachments={} causes={}{}{}{} "
                                 "native_attachment={} buffer_writes={} image_writes={}",
                                 fragment_hash, count + (db_desc.first ? 1u : 0u),
                                 (causes & VideoCore::NativePassSideEffects) ? "side-effects " : "",
                                 (causes & VideoCore::NativePassMsaa) ? "msaa " : "",
                                 (causes & VideoCore::NativePassAttachment) ? "native-attachment " : "",
                                 (causes & VideoCore::NativePassMismatch) ? "scale-mismatch" : "",
                                 native_desc, fragment_buffer_writes, fragment_image_writes);
                    }
                }
                // Promote only when a scaled attachment must follow its native peers; an
                // all-native pass (size-protected or already promoted) keeps each plan as is.
                if (any_scaled) {
                    for (u32 i = 0; i < count; ++i)
                        if (cb_descs[i].first) texture_cache.GetImage(cb_descs[i].first).ForceNative("mixed attachment pass");
                    if (db_desc.first) texture_cache.GetImage(db_desc.first).ForceNative("mixed attachment pass");
                }
            } else if (has_attachment) {
                render_scale_eighths = attachment_scale;
            }
        }
    }
    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(liverpool->regs);
    push_data.SetRenderScale(render_scale_eighths);
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        set_writes.resize(set_writes.size() + stage->buffers.size() + stage->images.size() +
                          stage->samplers.size());
        stage->PushUd(binding, push_data);
        {
            Common::Profiler::FineScope buffers_scope{"Bind.Buffers"};
            BindBuffers(*stage, binding, push_data);
        }
        {
            Common::Profiler::FineScope textures_scope{"Bind.Textures"};
            BindTextures(*stage, binding);
        }
        uses_dma |= stage->uses_dma;
        if (stage->uses_dma) {
            dma_unbounded |= stage->dma_unbounded || stage->dma_read_bases.empty();
            for (const auto& fetch : stage->dma_read_bases) {
                u64 base{};
                // EmitContext::DefineReadConst shifts the U32 dword offset before
                // widening: every read lies in [base, base + 4 GiB). Do not trim
                // an overlapping resident range; its existing image alias handling
                // may need the entire image, including aligned prefix/suffix pages.
                bool valid = true;
                for (u32 i = 0; i < 2; ++i)
                    if ((fetch.load_mask & (1U << i)) &&
                        fetch.offsets[i] >= stage->flattened_ud_buf.size())
                        valid = false;
                if (!valid || !fetch.Fetch(stage->flattened_ud_buf.data(), &base) ||
                    base >= VideoCore::BufferCache::DmaAddressSpaceSize ||
                    base > VideoCore::BufferCache::DmaAddressSpaceSize - (u64{1} << 32)) {
                    dma_unbounded = true;
                    break;
                }
                const VideoCore::BufferCache::DmaRange range{base, base + (u64{1} << 32)};
                if (std::ranges::find(dma_ranges, range) == dma_ranges.end())
                    dma_ranges.push_back(range);
            }
        }
    }

    if (uses_dma) {
        Common::Profiler::Scope dma_scope{"Bind.DmaSync"};
        const auto dma_reads = buffer_cache.SynchronizeDmaBuffers(
            dma_unbounded ? std::span<const VideoCore::BufferCache::DmaRange>{}
                          : std::span<const VideoCore::BufferCache::DmaRange>{dma_ranges.data(),
                                                                              dma_ranges.size()});
        for (const auto& read : dma_reads) {
            TrackRead(read.buffer, read.offset, read.size);
        }
        fault_process_pending = true;
    }

    if (VideoCore::UploadDiagnostics::cb_snapshot_hash.load(std::memory_order_acquire)) [[unlikely]]
        SnapshotBoundGpuBuffers(*pipeline);
    return true;
}

void Rasterizer::SnapshotBoundGpuBuffers(const Pipeline& pipeline) {
    using namespace VideoCore::UploadDiagnostics;
    u64 wanted{};
    {
        std::scoped_lock lock{cb_snapshot_mutex};
        wanted = cb_snapshot_hash.load(std::memory_order_acquire);
        if (!wanted || cb_snapshot_busy.load() ||
            std::ranges::none_of(pipeline.GetStages(), [&](const auto* stage) {
                return stage && stage->pgm_hash == wanted;
            }))
            return;
        if (cb_snapshot_skip.load()) {
            cb_snapshot_skip.fetch_sub(1);
            return;
        }
        cb_snapshot_busy.store(true);
        cb_snapshot_hash.store(0);
    }
    struct Copy {
        u32 binding;
        u64 offset, size;
    };
    std::vector<Copy> copies;
    std::ostringstream metadata;
    u64 total{};
    u32 binding{};
    for (const auto* stage : pipeline.GetStages()) {
        if (!stage)
            continue;
        metadata << "stage=" << magic_enum::enum_name(stage->sw_stage) << " hash=" << std::hex
                 << stage->pgm_hash << std::dec << '\n';
        for (const auto& desc : stage->buffers) {
            const auto& info = buffer_infos.at(binding);
            const u64 size = info.range & ~u64{3};
            metadata << "buffer=" << binding << " type=" << u32(desc.buffer_type)
                     << " descriptor_offset=" << info.offset << " descriptor_bytes=" << info.range;
            if (!desc.IsSpecial()) {
                const auto sharp = desc.GetSharp(*stage);
                metadata << " guest_address=" << u64(sharp.base_address)
                         << " guest_bytes=" << sharp.GetSize();
            }
            if (info.buffer && size && size <= (32u << 20) - total) {
                metadata << " captured_offset=" << total << " captured_bytes=" << size;
                copies.push_back({binding, total, size});
                total += size;
            } else
                metadata << " skipped=null-or-budget";
            metadata << '\n';
            ++binding;
        }
    }
    if (!total) {
        cb_snapshot_busy.store(false);
        return;
    }
    std::unique_ptr<VideoCore::Buffer> output;
    try {
        output = std::make_unique<VideoCore::Buffer>(instance, 0, total,
                                                     VideoCore::MemoryType::HostCached);
    } catch (const std::exception& e) {
        cb_snapshot_busy.store(false);
        LOG_ERROR(Render_Vulkan, "cb_snapshot allocation failed: {}", e.what());
        return;
    }
    scheduler.EndRendering(RenderBreak::Download);
    runtime.FlushBarriers();
    const auto cmd = scheduler.CommandBuffer();
    const vk::MemoryBarrier2 before{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                    .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                    .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                                    .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    for (const auto& copy : copies) {
        const auto& info = buffer_infos[copy.binding];
        cmd.copyBuffer(info.buffer, output->Handle(),
                       vk::BufferCopy{info.offset, copy.offset, copy.size});
    }
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask =
            vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite |
                         vk::AccessFlagBits2::eHostRead};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) / "gpu-buffers" /
                      fmt::format("buffers-{}-{:x}", stamp, wanted);
    const auto push = push_data;
    scheduler.DeferOperation(
        [output = std::move(output), path, total, text = metadata.str(), push]() {
            try {
                output->Invalidate(0, total);
                std::filesystem::create_directories(path.parent_path());
                std::ofstream data(path.string() + ".bin", std::ios::binary);
                data.write(reinterpret_cast<const char*>(output->mapped_data.data()), total);
                data.close();
                std::ofstream meta(path.string() + ".txt");
                meta << text;
                meta.close();
                std::ofstream pc(path.string() + ".push", std::ios::binary);
                pc.write(reinterpret_cast<const char*>(&push), sizeof(push));
                pc.close();
                if (!data || !meta || !pc)
                    throw std::runtime_error("snapshot write failed");
                LOG_INFO(Render_Vulkan, "cb_snapshot ready {} bytes={}", path.string(), total);
            } catch (const std::exception& e) {
                LOG_ERROR(Render_Vulkan, "cb_snapshot failed: {}", e.what());
            }
            cb_snapshot_busy.store(false);
        });
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline) {
    const auto& regs = liverpool->regs;
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    const bool vb_watch = VideoCore::UploadDiagnostics::vb_watch.load(std::memory_order_relaxed);
    if (vb_watch) [[unlikely]] {
        if (const auto& fetch = pipeline->GetFetchShader()) {
            VbWatch::Capture(*pipeline, *fetch, pipeline->GetStage(Shader::SwStage::Vertex));
        }
        const auto vs_hash = FrameShape::StageHashes(*pipeline).first;
        for (auto& buffer : guest_buffers) {
            if (buffer.base_address != 0 && buffer.GetSize() > 0 &&
                !memory->IsValidMapping(buffer.base_address, buffer.GetSize())) {
                VbWatch::ReportInvalid(buffer, vs_hash, liverpool->flip_epoch);
                buffer.base_address = 0;
            }
        }
    }

    if (instance.IsVertexInputDynamicState()) {
        // Update current vertex inputs.
        const auto cmdbuf = scheduler.CommandBuffer();
        cmdbuf.setVertexInputEXT(bindings, attributes);
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
        }
    }

    // Merge connecting ranges together
    VertexInputs<BufferRange> ranges_merged{};
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    for (auto& range : ranges_merged) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        std::tie(range.buffer, range.offset) =
            buffer_cache.ObtainBuffer(range.base_address, size, false);
        TrackRead(range.buffer, range.offset, size);
        if (AmdGpu::Pm4Trace::Active()) [[unlikely]] {
            // Binding 0x8000: a merged vertex buffer range, hashed up to 64 KiB.
            const auto* data = reinterpret_cast<const u8*>(range.base_address);
            AmdGpu::Pm4Trace::NoteHost(
                AmdGpu::Pm4Trace::HostEvent::BufferData, range.base_address, size,
                XXH3_64bits(data, std::min<u64>(size, 64_KB)),
                (u64(Shader::SwStage::Vertex) << 32) | 0x8000u,
                std::string_view{reinterpret_cast<const char*>(data), std::min<u64>(size, 64)});
        }
    }

    // Bind vertex buffers
    VertexInputs<vk::Buffer> host_buffers;
    VertexInputs<vk::DeviceSize> host_offsets;
    VertexInputs<vk::DeviceSize> host_sizes;
    VertexInputs<vk::DeviceSize> host_strides;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                    return buffer.base_address >= range.base_address &&
                           buffer.base_address < range.end_address;
                });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(buffer.GetSize());
        host_strides.push_back(buffer.GetStride());
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    const auto num_buffers = guest_buffers.size();
    if (instance.IsVertexInputDynamicState()) {
        cmdbuf.bindVertexBuffers(0, num_buffers, host_buffers.data(), host_offsets.data());
    } else {
        cmdbuf.bindVertexBuffers2(0, num_buffers, host_buffers.data(), host_offsets.data(),
                                  host_sizes.data(), host_strides.data());
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset) {
    const auto& regs = liverpool->regs;

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + index_offset * index_size;

    // Bind index buffer.
    const u32 index_buffer_size = regs.num_indices * index_size;
    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(index_address, index_buffer_size, false);
    TrackRead(buffer, offset, index_buffer_size);
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindIndexBuffer(buffer->Handle(), offset, index_type);
}

void Rasterizer::TrackRead(const VideoCore::Buffer* buffer, u64 offset, u64 size) {
    // Streamed data is a CPU snapshot the GPU only reads, in a stream range reused only after
    // the GPU is done with it, so no barrier ever involves it.
    if (buffer_cache.IsStreamBuffer(buffer) &&
        !VideoCore::UploadDiagnostics::stream_barriers.load(std::memory_order_relaxed)) {
        return;
    }
    needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size);
    bound_buffers.emplace_back(buffer, offset, static_cast<u32>(size), false);
}

void Rasterizer::ResetBindings(bool is_compute) {
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    for (const auto [buffer, offset, size, is_written] : bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        const auto write_flag =
            is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone;
        runtime.AccessBuffer(buffer, offset, size, dst_stage,
                             vk::AccessFlagBits2::eShaderRead | write_flag);
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    const u64 copy_size = buf0.GetSize();
    const u64 image_size = image0.info.guest_size;
    if (image_size != image1.info.guest_size || image0.info.pitch != image1.info.pitch ||
        image_size > copy_size || image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // The copy may run past the images: allocation padding, or a stencil plane stored behind a
    // depth plane. That tail is copied as plain memory below, which is only equivalent when no
    // cached image lives there on the destination side.
    const AmdGpu::Buffer& src_buf = desc0.is_written ? buf1 : buf0;
    const AmdGpu::Buffer& dst_buf = desc0.is_written ? buf0 : buf1;
    const u64 tail_size = copy_size - image_size;
    if (tail_size && texture_cache.HasImageInRange(dst_buf.base_address + image_size, tail_size)) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    if (instance.IsMaintenance8Supported() ||
        src_image.info.props.is_depth == dst_image.info.props.is_depth) {
        runtime.CopyImage(&src_image, &dst_image);
    } else {
        runtime.CopyColorAndDepth(&src_image, &dst_image);
    }
    dst_image.flags |= VideoCore::ImageFlagBits::GpuModified;
    dst_image.flags &= ~VideoCore::ImageFlagBits::Dirty;
    MissingContent::Read(src_image.info.guest_address, src_image.info.guest_size);
    MissingContent::Overwrite(dst_image.info.guest_address, dst_image.info.guest_size);

    if (tail_size) {
        const auto [src_buffer, src_offset] = buffer_cache.ObtainBuffer(
            src_buf.base_address + image_size, static_cast<u32>(tail_size), false);
        const auto [dst_buffer, dst_offset] = buffer_cache.ObtainBuffer(
            dst_buf.base_address + image_size, static_cast<u32>(tail_size), true);
        scheduler.EndRendering(Vulkan::RenderBreak::ImageCopy);
        const vk::BufferCopy tail_copy{src_offset, dst_offset, tail_size};
        runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&tail_copy, 1});
    }
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    const auto clear_value = [&] {
        const float* values = reinterpret_cast<float*>(buf0.base_address);
        return vk::ClearValue{
            .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
        };
    };

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);

    // Image clear must be valid
    if (!image1_id || texture_cache.GetImage(image1_id).info.guest_size != buf1.GetSize() ||
        texture_cache.GetImage(image1_id).info.num_bits != buf1_bpp ||
        texture_cache.GetImage(image1_id).info.props.is_depth) {
        // Arrays and cube maps are often cleared one layer (or mip) per dispatch: clear exactly
        // that subresource. Other subresources keep their contents, so pending uploads of the
        // image are applied first instead of being dropped.
        const auto slice = texture_cache.FindImageSlice(buf1.base_address, buf1.GetSize());
        if (!slice) {
            return false;
        }
        VideoCore::Image& image = texture_cache.GetImage(slice->id);
        if (image.info.num_bits != buf1_bpp || image.info.props.is_depth ||
            image.info.num_samples > 1) {
            return false;
        }
        if (True(image.flags & VideoCore::ImageFlagBits::Dirty)) {
            texture_cache.UpdateImage(slice->id);
        }
        image.Clear(clear_value(), {.base = {.level = slice->level, .layer = slice->layer},
                            .extent = {.levels = 1, .layers = 1}});
        image.flags |= VideoCore::ImageFlagBits::GpuModified;
        return true;
    }
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);

    // Perform image clear
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    image1.Clear(clear_value(), range);
    image1.flags |= VideoCore::ImageFlagBits::GpuModified;
    image1.flags &= ~VideoCore::ImageFlagBits::Dirty;
    return true;
}

void Rasterizer::BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data) {
    const u64 alignment = instance.StorageMinAlignment();
    for (const auto& desc : stage.buffers) {
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                // GDS is only reached through atomics (ds_append/consume, gds ds_* ops), so every
                // use writes it. Register the access: a following DMA of a counter out of GDS
                // (indirect dispatch arguments) must wait for this shader.
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |= runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(), true);
                bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), true);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.flattened_ud_buf.size() * sizeof(u32);
                const u64 offset =
                    vk_buffer.Copy(stage.flattened_ud_buf.data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                if (AmdGpu::Pm4Trace::Active()) [[unlikely]] {
                    // Address 0: the flattened user data (what the shader read through SRTs).
                    const auto* data = reinterpret_cast<const u8*>(stage.flattened_ud_buf.data());
                    AmdGpu::Pm4Trace::NoteHost(
                        AmdGpu::Pm4Trace::HostEvent::BufferData, 0, ubo_size,
                        XXH3_64bits(data, ubo_size), (u64(stage.sw_stage) << 32) | 0xffffu,
                        std::string_view{reinterpret_cast<const char*>(data),
                                         std::min<u64>(ubo_size, 192)});
                }
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (liverpool->regs.clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = liverpool->regs.clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableRootBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = liverpool->GetCsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp = desc.GetSharp(stage);
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                if (size != vsharp.GetSize() && clamped_buffer_stages.size() < 64 &&
                    clamped_buffer_stages.insert(stage.pgm_hash).second) {
                    LOG_WARNING(Render,
                                "Clamped buffer {:#x} size from {} to {} for stage {:#x} "
                                "(once per stage, at most 64 stages per renderer)",
                                u64(vsharp.base_address), vsharp.GetSize(), size, stage.pgm_hash);
                }
                const auto [buffer, offset] = buffer_cache.ObtainBuffer(
                    vsharp.base_address, size, desc.is_written, desc.is_formatted);
                if (!desc.is_written &&
                    VideoCore::UploadDiagnostics::ub_watch.load(std::memory_order_relaxed))
                    [[unlikely]] {
                    UbWatch::Check(vsharp.base_address, size, stage.pgm_hash,
                                   liverpool->flip_epoch);
                }
                if (!desc.is_written && AmdGpu::Pm4Trace::Active()) [[unlikely]] {
                    // Contents as the guest left them when this draw bound the buffer.
                    const auto* data = reinterpret_cast<const u8*>(vsharp.base_address);
                    const u64 hashed = std::min<u64>(size, 64_KB);
                    AmdGpu::Pm4Trace::NoteHost(
                        AmdGpu::Pm4Trace::HostEvent::BufferData, vsharp.base_address, size,
                        XXH3_64bits(data, hashed),
                        (u64(stage.sw_stage) << 32) | binding.buffer,
                        std::string_view{reinterpret_cast<const char*>(data),
                                         std::min<u64>(size, 192)});
                }
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                push_data.AddOffset(binding.buffer, adjust);
                buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                // A streamed snapshot needs no barrier tracking: see TrackRead.
                const bool snapshot =
                    !desc.is_written && buffer_cache.IsStreamBuffer(buffer) &&
                    !VideoCore::UploadDiagnostics::stream_barriers.load(std::memory_order_relaxed);
                if (!snapshot) {
                    bound_buffers.emplace_back(buffer, offset, size, desc.is_written);
                }
                if (desc.is_written) {
                    // A shader may read what it writes.
                    MissingContent::Read(vsharp.base_address, size);
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    Common::Profiler::Scope invalidate_scope{"Bind.InvalidateGpu"};
                    texture_cache.InvalidateMemoryFromGPU(
                        vsharp.base_address, size,
                        VideoCore::UploadDiagnostics::DirtySource::GpuStorageWrite, stage.pgm_hash);
                }
                if (!snapshot && runtime.IsBufferAccessed(buffer, offset, size, desc.is_written)) {
                    needs_barrier = true;
                    const vk::BufferMemoryBarrier2 access{
                        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                        .dstAccessMask = desc.is_written ? vk::AccessFlagBits2::eShaderWrite
                                                         : vk::AccessFlagBits2::eShaderRead,
                    };
                    scheduler.NoteBarrierSource(desc.is_written ? "shader-write" : "shader-read",
                                                vsharp.base_address, size, access, stage.pgm_hash);
                }
            }
        }

        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &buffer_infos.back();
        ++binding.buffer;
    }
}

// The guest buffer bindings of a kernel, without the recompiler's internal buffers (flattened
// user data, BDA page table, fault buffer) that pointer reads add.
static boost::container::static_vector<const Shader::BufferResource*, 4> GuestBuffers(
    const Shader::Info& info) {
    boost::container::static_vector<const Shader::BufferResource*, 4> guest;
    for (const auto& buffer : info.buffers) {
        if (buffer.buffer_type != Shader::BufferType::Guest) {
            continue;
        }
        if (guest.size() == guest.capacity()) {
            return {};
        }
        guest.push_back(&buffer);
    }
    return guest;
}

// Pattern-fill kernel (shaped like the Gnmx toolkit clear), GCN CI encoding. Matching the
// whole program pins its exact semantics; for i = tgid.x * 64 + tid.x:
//   if (i < ctl[0] && i < dst.num_records) dst[i] = src[ctl[1] & i]   (src[k] = 0 past its end)
// Raw dword copy kernel, GCN CI encoding. Work group g copies elements g*128 + tid and
// g*128 + 64 + tid: if (i < dst.num_records) dst[i] = src[i]  (idxen: src[i] = 0 past its end).
static constexpr std::array<u32, 25> RawCopyCode{
    0xbeeb03ff, 0x0000000f, // s_mov_b32 vcc_hi, 15 (binary info marker)
    0x8f088708,             // s_lshl_b32 s8, s8, 7
    0xd2ba0001, 0x04010008, // v_sad_u32 v1, s8, 0, v0
    0x816ac008,             // s_add_i32 vcc_lo, s8, 64
    0xd2ba0000, 0x0401006a, // v_sad_u32 v0, vcc_lo, 0, v0
    0xe0302000, 0x80000201, // buffer_load_dword v2, v1, s[0:3], 0 idxen
    0xe0302000, 0x80000300, // buffer_load_dword v3, v0, s[0:3], 0 idxen
    0xbe82047e,             // s_mov_b64 s[2:3], exec
    0xd1a80000, 0x00020206, // v_cmpx_gt_u32 s[0:1], s6, v1       i < dst.num_records
    0xbf8c0f71,             // s_waitcnt vmcnt(1)
    0xe0702000, 0x80410201, // buffer_store_dword v2, v1, s[4:7], 0 idxen slc
    0xbefe0402,             // s_mov_b64 exec, s[2:3]
    0xd1a80000, 0x00020006, // v_cmpx_gt_u32 s[0:1], s6, v0
    0xbf8c0f71,             // s_waitcnt vmcnt(1)
    0xe0702000, 0x80410300, // buffer_store_dword v3, v0, s[4:7], 0 idxen slc
    0xbf810000,             // s_endpgm
};

// The same copy with 256-thread groups (elements g*512 + tid and g*512 + 256 + tid), both
// sharps loaded through a user-data pointer.
static constexpr std::array<u32, 28> RawCopy256Code{
    0xbeeb03ff, 0x00000013, // s_mov_b32 vcc_hi, 19 (binary info marker)
    0x8f088902,             // s_lshl_b32 s8, s2, 9
    0xc0c00100,             // s_load_dwordx8 s[0:7], s[0:1], 0     src, dst
    0xd2ba0001, 0x04010008, // v_sad_u32 v1, s8, 0, v0
    0x816aff08, 0x00000100, // s_add_i32 vcc_lo, s8, 0x100
    0xd2ba0000, 0x0401006a, // v_sad_u32 v0, vcc_lo, 0, v0
    0xbf8c007f,             // s_waitcnt lgkmcnt(0)
    0xe0302000, 0x80000201, // buffer_load_dword v2, v1, s[0:3], 0 idxen
    0xe0302000, 0x80000300, // buffer_load_dword v3, v0, s[0:3], 0 idxen
    0xbe82047e,             // s_mov_b64 s[2:3], exec
    0xd1a80000, 0x00020206, // v_cmpx_gt_u32 s[0:1], s6, v1       i < dst.num_records
    0xbf8c0f71,             // s_waitcnt vmcnt(1)
    0xe0702000, 0x80410201, // buffer_store_dword v2, v1, s[4:7], 0 idxen slc
    0xbefe0402,             // s_mov_b64 exec, s[2:3]
    0xd1a80000, 0x00020006, // v_cmpx_gt_u32 s[0:1], s6, v0
    0xbf8c0f71,             // s_waitcnt vmcnt(1)
    0xe0702000, 0x80410300, // buffer_store_dword v3, v0, s[4:7], 0 idxen slc
    0xbf810000,             // s_endpgm
};

bool Rasterizer::TryComputeRawImageCopy(const Shader::Info& cs,
                                        const AmdGpu::ComputeProgram& program) {
    namespace Diag = VideoCore::UploadDiagnostics;
    // Cheap rejects first: this runs for every direct dispatch.
    if (!cs.images.empty() || program.num_thread_x.partial != 0 || program.start_x != 0 ||
        program.dim_x == 0 || program.dim_y != 1 || program.dim_z != 1) {
        return false;
    }
    const auto buffers = GuestBuffers(cs);
    if (buffers.size() != 2 || buffers[0]->is_written || !buffers[1]->is_written) {
        return false;
    }
    // Elements one work group copies.
    u32 group_elements = 0;
    const auto* code = program.Address<const u32*>();
    if (program.num_thread_x.full == 64 &&
        !std::memcmp(code, RawCopyCode.data(), sizeof(RawCopyCode))) {
        group_elements = 128;
    } else if (program.num_thread_x.full == 256 &&
               !std::memcmp(code, RawCopy256Code.data(), sizeof(RawCopy256Code))) {
        group_elements = 512;
    } else {
        return false;
    }
    if (Diag::raw_copy_off.load(std::memory_order_relaxed)) {
        return false;
    }
    const auto fallback = [] {
        Diag::raw_copy_fallbacks.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    const AmdGpu::Buffer src = buffers[0]->GetSharp(cs);
    const AmdGpu::Buffer dst = buffers[1]->GetSharp(cs);
    const auto plain = [](const AmdGpu::Buffer& buffer) {
        return buffer.GetStride() == 4 && !buffer.swizzle_enable && !buffer.add_tid_enable &&
               buffer.base_address != 0;
    };
    if (!plain(src) || !plain(dst)) {
        return fallback();
    }
    // Bytes copied; the source must supply all of them (past its end the kernel writes zeros).
    const u64 bytes = std::min<u64>(dst.num_records, u64(program.dim_x) * group_elements) * 4;
    if (!bytes || u64(src.num_records) * 4 < bytes ||
        (src.base_address < dst.base_address + bytes && dst.base_address < src.base_address + bytes)) {
        return fallback();
    }

    // Both ranges must be exactly the memory of an image with the same layout, so the byte copy
    // is an image copy.
    const auto src_id = texture_cache.FindImageFromRange(src.base_address, bytes);
    const auto dst_id = texture_cache.FindImageFromRange(dst.base_address, bytes, false);
    if (!src_id || !dst_id) {
        return fallback();
    }
    VideoCore::Image& src_image = texture_cache.GetImage(src_id);
    VideoCore::Image& dst_image = texture_cache.GetImage(dst_id);
    const auto& si = src_image.info;
    const auto& di = dst_image.info;
    if (si.guest_address != src.base_address || di.guest_address != dst.base_address ||
        si.guest_size != bytes || di.guest_size != bytes || si.pitch != di.pitch ||
        si.num_bits != di.num_bits || si.tile_mode != di.tile_mode ||
        si.array_mode != di.array_mode || si.size != di.size ||
        si.resources.levels != di.resources.levels || si.resources.layers != di.resources.layers ||
        si.num_samples != di.num_samples) {
        return fallback();
    }

    // Newer memory under the source (CPU or buffer writes) is uploaded first.
    if (True(src_image.flags & VideoCore::ImageFlagBits::Dirty)) {
        texture_cache.UpdateImage(src_id);
    }
    // Every other image over the destination bytes is overwritten through memory.
    texture_cache.InvalidateMemoryFromGPU(dst.base_address, bytes,
                                          VideoCore::UploadDiagnostics::DirtySource::GpuCopy);
    if (instance.IsMaintenance8Supported() || si.props.is_depth == di.props.is_depth) {
        runtime.CopyImage(&src_image, &dst_image);
    } else {
        runtime.CopyColorAndDepth(&src_image, &dst_image);
    }
    dst_image.flags |= VideoCore::ImageFlagBits::GpuModified;
    dst_image.flags &= ~VideoCore::ImageFlagBits::Dirty;
    MissingContent::Read(src.base_address, bytes);
    MissingContent::Overwrite(dst.base_address, bytes);
    Diag::raw_copies.fetch_add(1, std::memory_order_relaxed);
    Diag::raw_copy_bytes.fetch_add(bytes, std::memory_order_relaxed);
    return true;
}

static constexpr std::array<u32, 19> GnmxFillCode{
    0xbeeb03ff, 0x0000000d, // s_mov_b32 vcc_hi, 13 (binary info marker)
    0x8f6a860c,             // s_lshl_b32 vcc_lo, s12, 6
    0xc2060900,             // s_buffer_load_dword s12, s[8:11], 0      count = ctl[0]
    0x4a00006a,             // v_add_i32 v0, vcc, vcc_lo, v0           i
    0xbf8c007f,             // s_waitcnt lgkmcnt(0)
    0x7da8000c,             // v_cmpx_gt_u32 vcc, s12, v0              i < count
    0xbf88000a,             // s_cbranch_execz end
    0xc2040901,             // s_buffer_load_dword s8, s[8:11], 1      mask = ctl[1]
    0xbf8c007f,             // s_waitcnt lgkmcnt(0)
    0x36020008,             // v_and_b32 v1, s8, v0
    0xe0002000, 0x80000101, // buffer_load_format_x v1, v1, s[0:3] idxen
    0xd1a80000, 0x00020006, // v_cmpx_gt_u32 s[0:1], s6, v0             i < dst.num_records
    0xbf8c0f70,             // s_waitcnt vmcnt(0)
    0xe0102000, 0x80010100, // buffer_store_format_x v1, v0, s[4:7] idxen
    0xbf810000,             // s_endpgm
};

bool Rasterizer::TryComputeImageFill(const Shader::Info& cs,
                                     const AmdGpu::ComputeProgram& program) {
    using VideoCore::UploadDiagnostics::FillOutcome;
    // Cheap rejects first: this runs for every direct dispatch.
    if (cs.buffers.size() != 3 || !cs.images.empty() || program.num_thread_x.full != 64 ||
        program.start_x != 0 || program.dim_x == 0) {
        return false;
    }
    const auto& ctl_desc = cs.buffers[0];
    const auto& src_desc = cs.buffers[1];
    const auto& dst_desc = cs.buffers[2];
    if (ctl_desc.is_formatted || ctl_desc.is_written || !src_desc.is_formatted ||
        src_desc.is_written || !dst_desc.is_formatted || !dst_desc.is_written ||
        std::memcmp(program.Address<const u32*>(), GnmxFillCode.data(), sizeof(GnmxFillCode))) {
        return false;
    }
    const auto fallback = [](FillOutcome outcome) {
        VideoCore::UploadDiagnostics::NoteFill(outcome, 0, 0);
        return false;
    };
    if (VideoCore::UploadDiagnostics::fill_clear_off.load(std::memory_order_relaxed)) {
        return fallback(FillOutcome::Disabled);
    }

    // Element layout must be one plain dword per index on both sides for a bit-exact fill.
    const AmdGpu::Buffer ctl = ctl_desc.GetSharp(cs);
    const AmdGpu::Buffer src = src_desc.GetSharp(cs);
    const AmdGpu::Buffer dst = dst_desc.GetSharp(cs);
    const auto plain_dwords = [](const AmdGpu::Buffer& buffer) {
        const auto nfmt = buffer.GetNumberFmt();
        return buffer.GetDataFmt() == AmdGpu::DataFormat::Format32 &&
               (nfmt == AmdGpu::NumberFormat::Uint || nfmt == AmdGpu::NumberFormat::Sint) &&
               buffer.GetStride() == 4 && !buffer.swizzle_enable && !buffer.add_tid_enable;
    };
    if (!plain_dwords(dst) || (src.num_records && !plain_dwords(src)) || ctl.GetSize() < 8 ||
        !dst.base_address) {
        return fallback(FillOutcome::Pattern);
    }
    if (buffer_cache.IsRegionGpuModified(ctl.base_address, 8)) {
        return fallback(FillOutcome::GpuResident);
    }
    std::array<u32, 2> control{};
    if (!memory->TryReadSrtMemory(ctl.base_address, control.data(), sizeof(control))) {
        return fallback(FillOutcome::Pattern);
    }
    const auto [count, mask] = control;
    const u64 threads = program.num_thread_x.partial
                            ? u64(program.dim_x - 1) * 64 + program.num_thread_x.partial
                            : u64(program.dim_x) * 64;
    const u64 elements = std::min<u64>({count, dst.num_records, threads});
    if (!elements) {
        return fallback(FillOutcome::NoImage);
    }

    // The written values repeat with period mask + 1 when that is a small power of two;
    // with an empty source every load returns 0 whatever the mask.
    std::array<u32, 16> pattern{};
    u32 period = 1;
    if (src.num_records) {
        if (mask >= pattern.size() || !std::has_single_bit(mask + 1)) {
            return fallback(FillOutcome::Pattern); // index follows i: a copy, not a fill
        }
        period = mask + 1;
        const u32 loaded = std::min(period, src.num_records);
        if (buffer_cache.IsRegionGpuModified(src.base_address, loaded * 4)) {
            return fallback(FillOutcome::GpuResident);
        }
        for (u32 at = 0; at < loaded * 4; at += 8) {
            if (!memory->TryReadSrtMemory(src.base_address + at,
                                          reinterpret_cast<u8*>(pattern.data()) + at,
                                          std::min(8u, loaded * 4 - at))) {
                return fallback(FillOutcome::Pattern);
            }
        }
    }

    u32 images = 0;
    const u64 bytes = elements * 4;
    const auto outcome = texture_cache.ClearImagesForFill(
        dst.base_address, bytes, std::span{pattern.data(), period}, images);
    VideoCore::UploadDiagnostics::NoteFill(outcome, images, bytes);
    return outcome == FillOutcome::Cleared;
}

// Constant dword fill, GCN CI encoding, 256-thread groups. With P = the user-data pointer in
// s[0:1]: value = *(u32*)*(u64*)P, and for i in {g*512 + tid, g*512 + 256 + tid}:
//   if (i < dst.num_records) dst[i] = value            (dst sharp loaded through s[2:3])
static constexpr std::array<u32, 26> ConstantFill256Code{
    0xbeeb03ff, 0x00000014, // s_mov_b32 vcc_hi, 20 (binary info marker)
    0xc0400100,             // s_load_dwordx2 s[0:1], s[0:1], 0
    0x8f048904,             // s_lshl_b32 s4, s4, 9
    0xbf8c007f,             // s_waitcnt lgkmcnt(0)
    0xc0028100,             // s_load_dword s5, s[0:1], 0           value
    0xc0840300,             // s_load_dwordx4 s[8:11], s[2:3], 0    dst
    0xd2ba0001, 0x04010004, // v_sad_u32 v1, s4, 0, v0
    0xbf8c007f,             // s_waitcnt lgkmcnt(0)
    0x7e040205,             // v_mov_b32 v2, s5
    0x816aff04, 0x00000100, // s_add_i32 vcc_lo, s4, 0x100
    0xd2ba0000, 0x0401006a, // v_sad_u32 v0, vcc_lo, 0, v0
    0xbe86047e,             // s_mov_b64 s[6:7], exec
    0xd1a80004, 0x0002020a, // v_cmpx_gt_u32 s[4:5], s10, v1      i < dst.num_records
    0xe0702000, 0x80420201, // buffer_store_dword v2, v1, s[8:11], 0 idxen slc
    0xbefe0406,             // s_mov_b64 exec, s[6:7]
    0xd1a80004, 0x0002000a, // v_cmpx_gt_u32 s[4:5], s10, v0
    0xe0702000, 0x80420200, // buffer_store_dword v2, v0, s[8:11], 0 idxen slc
    0xbf810000,             // s_endpgm
};

bool Rasterizer::TryComputeConstantFill(const Shader::Info& cs,
                                        const AmdGpu::ComputeProgram& program) {
    using VideoCore::UploadDiagnostics::FillOutcome;
    // Cheap rejects first: this runs for every direct dispatch.
    if (!cs.images.empty() || program.num_thread_x.full != 256 ||
        program.num_thread_x.partial != 0 ||
        program.start_x != 0 || program.dim_x == 0 || program.dim_y != 1 || program.dim_z != 1 ||
        std::memcmp(program.Address<const u32*>(), ConstantFill256Code.data(),
                    sizeof(ConstantFill256Code))) {
        return false;
    }
    const auto fallback = [](FillOutcome outcome) {
        VideoCore::UploadDiagnostics::NoteFill(outcome, 0, 0);
        return false;
    };
    if (VideoCore::UploadDiagnostics::fill_clear_off.load(std::memory_order_relaxed)) {
        return fallback(FillOutcome::Disabled);
    }
    const auto buffers = GuestBuffers(cs);
    if (buffers.size() != 1 || !buffers[0]->is_written) {
        return fallback(FillOutcome::Pattern);
    }
    const AmdGpu::Buffer dst = buffers[0]->GetSharp(cs);
    if (dst.GetStride() != 4 || dst.swizzle_enable || dst.add_tid_enable || !dst.base_address) {
        return fallback(FillOutcome::Pattern);
    }
    // The value is read through two pointers; words the GPU wrote in this submission live only
    // in the buffer cache.
    constexpr u64 AddressMask = (u64{1} << 48) - 1;
    const VAddr pointer =
        ((u64{program.user_data[1]} << 32) | program.user_data[0]) & AddressMask;
    if (!pointer || buffer_cache.IsRegionGpuModified(pointer, 8)) {
        return fallback(FillOutcome::GpuResident);
    }
    u64 value_address{};
    if (!memory->TryReadSrtMemory(pointer, &value_address, sizeof(value_address))) {
        return fallback(FillOutcome::Pattern);
    }
    value_address &= AddressMask;
    if (!value_address || buffer_cache.IsRegionGpuModified(value_address, 4)) {
        return fallback(FillOutcome::GpuResident);
    }
    u32 value{};
    if (!memory->TryReadSrtMemory(value_address, &value, sizeof(value))) {
        return fallback(FillOutcome::Pattern);
    }
    const u64 bytes = std::min<u64>(dst.num_records, u64(program.dim_x) * 512) * 4;
    if (!bytes) {
        return fallback(FillOutcome::NoImage);
    }
    u32 images = 0;
    const auto outcome = texture_cache.ClearImagesForFill(dst.base_address, bytes,
                                                          std::span{&value, 1}, images, true);
    VideoCore::UploadDiagnostics::NoteFill(outcome, images, bytes);
    return outcome == FillOutcome::Cleared;
}

// Constant-colour image fill (GCN CI encoding), one texel per thread of 8x8 groups:
//   image[tgid.xy * 8 + tid.xy] = color (the 16-byte buffer), mip/layer of the descriptor.
// Matching the whole program pins the semantics; out-of-range coordinates are dropped by
// the hardware, so a dispatch covering the level is exactly a clear of that subresource.
static constexpr std::array<u32, 15> ImageStoreFillCode{
    0xbeeb03ff, 0x00000009, // s_mov_b32 vcc_hi, 9 (binary info marker)
    0x8f008310,             // s_lshl_b32 s0, s16, 3                  tgid.x * 8
    0x8f018311,             // s_lshl_b32 s1, s17, 3                  tgid.y * 8
    0x4a000000,             // v_add_i32 v0, vcc, s0, v0              x
    0x4a020201,             // v_add_i32 v1, vcc, s1, v1              y
    0xc2800d00,             // s_buffer_load_dwordx4 s[0:3], s[12:15], 0   colour
    0xbf8c007f,             // s_waitcnt lgkmcnt(0)
    0x7e040200,             // v_mov_b32 v2, s0
    0x7e060201,             // v_mov_b32 v3, s1
    0x7e080202,             // v_mov_b32 v4, s2
    0x7e0a0203,             // v_mov_b32 v5, s3
    0xf0201f00, 0x00010200, // image_store v[2:5], v[0:1], s[4:11] dmask:0xf unorm
    0xbf810000,             // s_endpgm
};

bool Rasterizer::TryComputeImageStoreFill(const Shader::Info& cs,
                                          const AmdGpu::ComputeProgram& program) {
    // Cheap rejects first: this runs for every direct dispatch. The recompiler may add
    // internal buffers (flattened user data, fault/BDA tables); exactly one guest buffer.
    const auto guest_buffers = std::ranges::count_if(
        cs.buffers, [](const Shader::BufferResource& b) { return !b.IsSpecial(); });
    if (cs.images.size() != 1 || guest_buffers != 1 || program.num_thread_x.full != 8 ||
        program.num_thread_y.full != 8 || program.num_thread_z.full != 1 ||
        program.num_thread_x.partial || program.num_thread_y.partial || program.start_x ||
        program.start_y || program.start_z || program.dim_z != 1) {
        return false;
    }
    const auto& image_desc = cs.images[0];
    const auto& color_desc = *std::ranges::find_if(
        cs.buffers, [](const Shader::BufferResource& b) { return !b.IsSpecial(); });
    if (!image_desc.is_written || image_desc.is_atomic || image_desc.is_depth ||
        color_desc.is_written || color_desc.is_formatted ||
        std::memcmp(program.Address<const u32*>(), ImageStoreFillCode.data(),
                    sizeof(ImageStoreFillCode))) {
        return false;
    }
    if (VideoCore::UploadDiagnostics::fill_clear_off.load(std::memory_order_relaxed)) {
        return false;
    }
    const AmdGpu::Image sharp = image_desc.GetSharp(cs);
    const AmdGpu::Buffer color = color_desc.GetSharp(cs);
    if (!sharp.Valid() || sharp.GetType() != AmdGpu::ImageType::Color2D ||
        sharp.NumSamples() != 1 || color.GetSize() < 16 || !color.base_address) {
        return false;
    }
    // The clear value is exact only where the store's conversion equals Vulkan's clear
    // conversion: float/normalized formats take the float bits, integer formats the raw
    // bits. sRGB and scaled formats keep the dispatch.
    const auto nfmt = sharp.GetNumberFmt();
    const bool is_float = nfmt == AmdGpu::NumberFormat::Float ||
                          nfmt == AmdGpu::NumberFormat::Unorm ||
                          nfmt == AmdGpu::NumberFormat::Snorm;
    const bool is_int = nfmt == AmdGpu::NumberFormat::Uint || nfmt == AmdGpu::NumberFormat::Sint;
    if ((!is_float && !is_int) || AmdGpu::IsBlockCoded(sharp.GetDataFmt())) {
        return false;
    }
    // The dispatch must cover the whole level the descriptor selects.
    const u32 level = sharp.base_level;
    const u32 width = std::max<u32>(u32(sharp.width + 1) >> level, 1);
    const u32 height = std::max<u32>(u32(sharp.height + 1) >> level, 1);
    if (u64(program.dim_x) * 8 < width || u64(program.dim_y) * 8 < height) {
        return false;
    }
    if (buffer_cache.IsRegionGpuModified(color.base_address, 16)) {
        return false; // colour produced by earlier GPU work: keep the real dispatch
    }
    std::array<u32, 4> value{};
    if (!memory->TryReadSrtMemory(color.base_address, value.data(), 8) ||
        !memory->TryReadSrtMemory(color.base_address + 8, value.data() + 2, 8)) {
        return false;
    }

    // Looked up as a sampled texture, not storage: the image keeps its render-scale plan
    // (its next attachment use re-plans it) instead of being pinned to native by a clear.
    VideoCore::TextureCache::ImageDesc desc{sharp, image_desc};
    desc.type = VideoCore::TextureCache::BindingType::Texture;
    const auto image_id = texture_cache.FindImage(desc);
    if (!image_id) {
        return false;
    }
    auto& image = texture_cache.GetImage(image_id);
    if (image.info.num_samples != 1 || image.info.props.is_depth ||
        image.info.num_bits != AmdGpu::NumBitsPerBlock(sharp.GetDataFmt())) {
        return false;
    }
    const u32 layer = desc.view_info.range.base.layer;
    const u32 view_level = desc.view_info.range.base.level;
    const bool whole = image.info.resources.levels == 1 && image.info.resources.layers == 1;
    if (!whole && True(image.flags & VideoCore::ImageFlagBits::Dirty)) {
        texture_cache.UpdateImage(image_id); // keep the other subresources' pending data
    }
    vk::ClearValue clear{};
    if (is_float) {
        std::memcpy(clear.color.float32.data(), value.data(), sizeof(value));
    } else {
        std::memcpy(clear.color.uint32.data(), value.data(), sizeof(value));
    }
    image.Clear(clear, {.base = {.level = view_level, .layer = layer},
                        .extent = {.levels = 1, .layers = 1}});
    image.flags |= VideoCore::ImageFlagBits::GpuModified;
    if (whole) {
        image.flags &= ~VideoCore::ImageFlagBits::Dirty;
    }
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_INFO(Render_Vulkan, "image store fill: {:#x} {}x{} level {} layer {} -> clear",
                 sharp.Address(), width, height, view_level, layer);
    }
    return true;
}

void Rasterizer::NoteDispatchDiagnostics(const Shader::Info& cs,
                                         const AmdGpu::ComputeProgram& program, bool indirect) {
    boost::container::small_vector<VideoCore::UploadDiagnostics::DispatchBinding, 8> bindings;
    bool writes_image = false;
    for (const auto& desc : cs.buffers) {
        if (desc.IsSpecial()) continue;
        const auto vsharp = desc.GetSharp(cs);
        auto& b = bindings.emplace_back();
        b.address = vsharp.base_address;
        b.size = vsharp.GetSize();
        b.stride = vsharp.GetStride();
        b.num_records = vsharp.num_records;
        b.data_format = static_cast<u8>(vsharp.GetDataFmt());
        b.num_format = static_cast<u8>(vsharp.GetNumberFmt());
        b.written = desc.is_written;
        b.formatted = desc.is_formatted;
        if (!b.address || !b.size) continue;
        const u64 head_size = std::min<u64>(b.size, sizeof(b.head));
        b.gpu_resident = buffer_cache.IsRegionGpuModified(b.address, head_size);
        if (!b.gpu_resident) {
            b.head_valid = true;
            for (u64 at = 0; at < head_size && b.head_valid; at += 8) {
                b.head_valid = memory->TryReadSrtMemory(
                    b.address + at, reinterpret_cast<u8*>(b.head.data()) + at,
                    std::min<u64>(8, head_size - at));
            }
        }
        bool base_match = false;
        b.images = texture_cache.DescribeImagesForDiagnostics(b.address, b.size, base_match);
        writes_image |= desc.is_written && base_match;
    }
    if (writes_image) {
        VideoCore::UploadDiagnostics::NoteDispatch(cs.pgm_hash, program.dim_x, program.dim_y,
                                                   program.dim_z, indirect, bindings);
    }
}

size_t Rasterizer::TextureBindKeyHash::operator()(const TextureBindKey& key) const noexcept {
    return XXH3_64bits(&key, sizeof(key));
}

namespace {
// Every field of a shader image resource that ImageDesc or FindImage depends on.
u32 TextureBindResource(const Shader::ImageResource& desc) {
    return u32(desc.is_depth) | u32(desc.is_atomic) << 1 | u32(desc.is_array) << 2 |
           u32(desc.is_r128) << 3 | u32(desc.requires_native_scale) << 4 |
           u32(desc.constant_mip_index) << 8 | u32(desc.mip_fallback_mode) << 16 |
           u32(desc.post_op) << 24;
}
constexpr size_t MaxTextureBinds = 4096;
} // namespace

void Rasterizer::BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding) {
    static_assert(std::has_unique_object_representations_v<TextureBindKey>);
    image_bindings.clear();
    image_bind_entries.clear();
    const u32 first_image_idx = image_infos.size();
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;
    const auto clear_texture_binds = [this] {
        texture_binds.clear();
        texture_bind_entries.clear();
        ++texture_binds_epoch;
    };
    // A cached resolution stays valid while no image was registered or unregistered.
    const auto refresh_texture_binds = [&] {
        const u64 generation = texture_cache.ImageSetGeneration();
        if (generation != texture_binds_generation || texture_binds.size() >= MaxTextureBinds) {
            clear_texture_binds();
            texture_binds_generation = generation;
        }
    };
    refresh_texture_binds();
    // Entry indices recorded below are only used if no clear happened meanwhile.
    const u64 binds_epoch_at_start = texture_binds_epoch;
    const auto no_binding = [this] {
        image_bindings.emplace_back(std::piecewise_construct, std::tuple{}, std::tuple{});
        image_bind_entries.push_back(~0u);
    };

    for (const auto& image_desc : stage.images) {
        const auto tsharp = image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            no_binding();
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        // Storage bindings always take FindImage: it promotes and tracks them on every use.
        const bool cacheable =
            !image_desc.is_written &&
            VideoCore::UploadDiagnostics::texture_bind_cache.load(std::memory_order_relaxed);
        TextureBindKey key{std::bit_cast<std::array<u64, 4>>(tsharp),
                           TextureBindResource(image_desc), 0};
        // A T# with a cached resolution passed these checks when it was resolved; an unmap
        // since then would have unregistered its image.
        const auto first_cached = cacheable ? texture_binds.find(key) : texture_binds.end();
        if (first_cached == texture_binds.end()) {
            if (texture_cache.IsMeta(tsharp.Address())) {
                LOG_WARNING(Render_Vulkan, "Unexpected metadata read by a shader (texture)");
            }
            if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
                !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt)) {
                LOG_WARNING(Render_Vulkan,
                            "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                            "data_format={}, num_format={}",
                            tsharp.Address(), tsharp.pitch, tsharp.width,
                            static_cast<u32>(data_fmt), static_cast<u32>(num_fmt));
                no_binding();
                image_descriptor_array_sizes.push_back(1);
                continue;
            }
        }

        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        const u32 num_bindings = image_desc.NumBindings(stage);
        // Same decision as the scale check in BindResources, at this image's unified binding.
        const u32 unified = binding.unified + std::accumulate(image_descriptor_array_sizes.begin(),
                                                              image_descriptor_array_sizes.end(), 0u);
        const bool scalable_write = num_bindings == 1 && instance.ScalePolicy().ShaderMapping() &&
                                    instance.ScalePolicy().scaled_storage &&
                                    ScalableStorageWrite(stage, image_desc, tsharp, unified);

        for (u32 i = 0; i < num_bindings; i++) {
            key.element = i;
            // Element 0 was looked up above, and nothing changed the cache since.
            const auto found = !cacheable ? texture_binds.end()
                               : i == 0   ? first_cached
                                          : texture_binds.find(key);
            u32 entry_index = found != texture_binds.end() ? found->second : ~0u;
            if (entry_index != ~0u) {
                auto& entry = texture_bind_entries[entry_index];
                if (const u64 tick = scheduler.CurrentTick(); entry.touched_tick != tick) {
                    if (texture_cache.TouchFoundTexture(entry.binding.first)) {
                        entry.touched_tick = tick;
                    } else {
                        // Unmapped by another thread since: nothing to sample for this draw,
                        // and later draws resolve (and check) every T# again.
                        clear_texture_binds();
                        no_binding();
                        continue;
                    }
                }
                image_bindings.emplace_back(entry.binding);
                VideoCore::UploadDiagnostics::texture_bind_hits.fetch_add(
                    1, std::memory_order_relaxed);
            } else {
                if (cacheable) {
                    VideoCore::UploadDiagnostics::texture_bind_misses.fetch_add(
                        1, std::memory_order_relaxed);
                }
                auto& [found_id, desc] = image_bindings.emplace_back(
                    std::piecewise_construct, std::tuple{}, std::tuple{tsharp, image_desc});
                desc.scalable_write = scalable_write;
                if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                    ASSERT(num_bindings == 1);
                    desc.view_info.range.base.level += image_desc.constant_mip_index;
                    desc.view_info.range.extent.levels = 1;
                } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                    desc.view_info.range.base.level += i;
                    desc.view_info.range.extent.levels = 1;
                }
                found_id = texture_cache.FindImage(desc);
                if (cacheable) {
                    // FindImage may have changed the image set, invalidating earlier entries.
                    refresh_texture_binds();
                    entry_index = static_cast<u32>(texture_bind_entries.size());
                    texture_bind_entries.push_back(
                        TextureBind{image_bindings.back(), scheduler.CurrentTick()});
                    texture_binds.emplace(key, entry_index);
                }
            }
            image_bind_entries.push_back(entry_index);
            auto& image_id = image_bindings.back().first;
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
            // Known before the second pass refreshes the images: a sampled binding of an image
            // this shader also writes may come first.
            image->usage.storage |= image_desc.is_written;
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    // Second pass to re-bind images that were updated after binding
    const bool fast_binds =
        texture_binds_epoch == binds_epoch_at_start &&
        VideoCore::UploadDiagnostics::texture_bind_fast.load(std::memory_order_relaxed);
    for (size_t index = 0; index < image_bindings.size(); ++index) {
        auto& [image_id, desc] = image_bindings[index];
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
            continue;
        }
        if (auto& old_image = texture_cache.GetImage(image_id); old_image.binding.needs_rebind) {
            old_image.binding = {};
            image_id = texture_cache.FindImage(desc);
        }

        bound_images.emplace_back(image_id);

        auto& image = texture_cache.GetImage(image_id);
        if (u64 wanted = VideoCore::UploadDiagnostics::stats_address.load(std::memory_order_relaxed);
            wanted != 0 && wanted == image.info.guest_address &&
            VideoCore::UploadDiagnostics::stats_address.compare_exchange_strong(wanted, 0))
            [[unlikely]] {
            texture_cache.LogImageStats(image_id);
        }
        scheduler.StageAccess(image.info.guest_address, image.info.guest_size, is_storage);
        MissingContent::Read(image.info.guest_address, image.info.guest_size);
        if (is_storage) {
            MissingContent::Write(image.info.guest_address, image.info.guest_size);
        }
        // A sampled texture rebound unchanged: same image and backing, no invalidation in the
        // texture cache since (so refreshing it would do nothing), and its layout state is the
        // one the last bind left (so the transition would record no barrier).
        TextureBind* entry = fast_binds && image_bind_entries[index] != ~0u
                                 ? &texture_bind_entries[image_bind_entries[index]]
                                 : nullptr;
        const bool general = (image.binding.force_general || image.binding.is_target) &&
                             !image.info.props.is_depth;
        const u64 content_generation = texture_cache.ContentGeneration();
        if (entry && !is_storage && !general && entry->content_generation == content_generation &&
            entry->bound_id == image_id && entry->backing_epoch == image.backing_epoch &&
            entry->state_version == image.state_version) {
            image.MarkSampled();
            image.usage.texture |= 1u;
            image_infos.emplace_back(VK_NULL_HANDLE, entry->view, entry->layout);
            VideoCore::UploadDiagnostics::texture_bind_fast_hits.fetch_add(
                1, std::memory_order_relaxed);
            continue;
        }
        auto& image_view = texture_cache.FindTexture(image_id, desc);

        // The image is either bound as storage in a separate descriptor or bound as render
        // target in feedback loop. Depth images are excluded because they can't be bound as
        // storage and feedback loop doesn't make sense for them
        if (general) {
            image.Transit(instance.IsAttachmentFeedbackLoopLayoutSupported() &&
                                  image.binding.is_target
                              ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                              : vk::ImageLayout::eGeneral,
                          vk::AccessFlagBits2::eShaderRead |
                              (image.info.props.is_depth
                                   ? vk::AccessFlagBits2::eDepthStencilAttachmentWrite
                                   : vk::AccessFlagBits2::eColorAttachmentWrite |
                                         vk::AccessFlagBits2::eColorAttachmentRead),
                          {}, {}, RenderBreak::SampledImage);
        } else {
            if (is_storage) {
                image.Transit(vk::ImageLayout::eGeneral,
                              vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                              desc.view_info.range, {}, RenderBreak::SampledImage);
            } else {
                const auto new_layout = image.info.props.is_depth
                                            ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                            : vk::ImageLayout::eShaderReadOnlyOptimal;
                image.Transit(new_layout, vk::AccessFlagBits2::eShaderRead,
                              desc.view_info.range, {}, RenderBreak::SampledImage);
            }
        }
        image.usage.storage |= is_storage;
        image.usage.texture |= !is_storage;

        const auto layout = image.backing->state.layout;
        image_infos.emplace_back(VK_NULL_HANDLE, *image_view.image_view, layout);
        if (entry && !is_storage && !general) {
            // The generation was read before FindTexture: an invalidation racing with this
            // bind makes the next one take the full path.
            entry->bound_id = image_id;
            entry->view = *image_view.image_view;
            entry->layout = layout;
            entry->content_generation = content_generation;
            entry->state_version = image.state_version;
            entry->backing_epoch = image.backing_epoch;
        }
    }

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& [bound_image_id, desc] = image_bindings[image_binding_idx];
        if (bound_image_id) {
            const auto& image = texture_cache.GetImage(bound_image_id);
            push_data.SetImageScale(binding.unified,
                image.ShaderScaleCode(desc.view_info.range.base.level));
        }
        const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &image_infos[image_info_idx];

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    for (const auto& sampler : stage.samplers) {
        auto ssharp = sampler.GetSharp(stage);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                liverpool->regs.ta_bc_base.Address() == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid S# max_aniso={}, filter_mode={}, mip_filter={}, "
                        "border_color_type={}, border_color_base={:#x}",
                        static_cast<u32>(ssharp.max_aniso.Value()),
                        static_cast<u32>(ssharp.filter_mode.Value()),
                        static_cast<u32>(ssharp.mip_filter.Value()),
                        static_cast<u32>(ssharp.border_color_type.Value()),
                        liverpool->regs.ta_bc_base.Address());
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler =
            texture_cache.GetCommandSampler(ssharp, liverpool->regs.ta_bc_base, sampler.is_depth);
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &image_infos.back();
    }
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    namespace Diag = VideoCore::UploadDiagnostics;
    const auto& key = pipeline->GetGraphicsKey();
    const u32 memo_mode = Diag::target_memo_mode.load(std::memory_order_relaxed);
    if (memo_mode == 0) {
        return BeginRenderingFull(pipeline);
    }
    const bool memo_hit = BeginMemoMatches(key);
    (memo_hit ? Diag::begin_memo_hits : Diag::begin_memo_misses)
        .fetch_add(1, std::memory_order_relaxed);
    if (memo_hit && memo_mode == 1) {
        return ApplyBeginMemo();
    }
    const auto state = BeginRenderingFull(pipeline);
    if (memo_hit && (!(state == begin_memo.state) || attachment_feedback_loop != begin_memo.feedback)) {
        // Verify mode: the memo would have been used and gives another state.
        Diag::memo_mismatches.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_WARNING(Render_Vulkan,
                        "target_memo verify: render state differs ({}x{} colors={} vs memo "
                        "{}x{} colors={}, feedback {} vs {})",
                        state.width, state.height, state.num_color_attachments,
                        begin_memo.state.width, begin_memo.state.height,
                        begin_memo.state.num_color_attachments, attachment_feedback_loop,
                        begin_memo.feedback);
        }
    }
    RecordBeginMemo(key, state);
    return state;
}

bool Rasterizer::BeginMemoMatches(const GraphicsPipelineKey& key) {
    const auto& memo = begin_memo;
    if (!memo.valid || scheduler.WantsPassDescription() || !scheduler.IsRendering() ||
        !(scheduler.GetRenderState() == memo.state) || memo.mrt_mask != key.mrt_mask ||
        memo.depth_samples != key.depth_samples || memo.color_samples != key.color_samples ||
        memo.regs != liverpool->reg_tracker.Generation(AmdGpu::RegGroup::Targets) ||
        memo.image_set != texture_cache.ImageSetGeneration() ||
        memo.content != texture_cache.ContentGeneration() ||
        memo.meta != texture_cache.MetaClearGeneration()) {
        return false;
    }
    const auto same = [&](u32 slot, VideoCore::ImageId id) {
        if (memo.ids[slot] != id) {
            return false;
        }
        if (!id) {
            return true;
        }
        const auto& image = texture_cache.GetImage(id);
        return !image.binding.needs_rebind && image.state_version == memo.state_versions[slot] &&
               bool(image.binding.is_bound) == memo.bound[slot];
    };
    const u32 num_cb = std::bit_width(key.mrt_mask);
    for (u32 cb = 0; cb < num_cb; ++cb) {
        if (!same(cb, cb_descs[cb].first)) {
            return false;
        }
    }
    return same(AmdGpu::NUM_COLOR_BUFFERS, db_desc.first);
}

RenderState Rasterizer::ApplyBeginMemo() {
    // What BeginRenderingFull does per draw that the open pass does not already hold: the
    // targets' pass accesses (merged into the pass at the draw) and their usage notes.
    const auto& memo = begin_memo;
    for (u32 slot = 0; slot < memo.ids.size(); ++slot) {
        const auto id = memo.ids[slot];
        if (!id) {
            continue;
        }
        auto& image = texture_cache.GetImage(id);
        scheduler.StageAccess(image.info.guest_address, image.info.guest_size, true);
        if (slot == AmdGpu::NUM_COLOR_BUFFERS) {
            image.usage.depth_target = true;
        } else {
            image.usage.render_target = 1u;
        }
        image.NoteTargetFrame(liverpool->flip_epoch);
    }
    attachment_feedback_loop = memo.feedback;
    return memo.state;
}

void Rasterizer::RecordBeginMemo(const GraphicsPipelineKey& key, const RenderState& state) {
    auto& memo = begin_memo;
    // A cleared attachment is loaded by the next draw: that state is never reused.
    bool clears = state.depth_stencil_attachment.depth_clear ||
                  state.depth_stencil_attachment.stencil_clear;
    for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
        clears |= state.color_attachments[cb].is_clear != 0;
    }
    memo.valid = !clears && !scheduler.WantsPassDescription();
    if (!memo.valid) {
        return;
    }
    memo.state = state;
    memo.feedback = attachment_feedback_loop;
    memo.regs = liverpool->reg_tracker.Generation(AmdGpu::RegGroup::Targets);
    memo.image_set = texture_cache.ImageSetGeneration();
    memo.content = texture_cache.ContentGeneration();
    memo.meta = texture_cache.MetaClearGeneration();
    memo.mrt_mask = key.mrt_mask;
    memo.color_samples = key.color_samples;
    memo.depth_samples = key.depth_samples;
    const u32 num_cb = std::bit_width(key.mrt_mask);
    const auto record = [&](u32 slot, VideoCore::ImageId id) {
        memo.ids[slot] = id;
        if (id) {
            const auto& image = texture_cache.GetImage(id);
            memo.state_versions[slot] = image.state_version;
            memo.bound[slot] = image.binding.is_bound;
        }
    };
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        record(cb, cb < num_cb && state.color_attachments[cb].image_view ? cb_descs[cb].first
                                                                         : VideoCore::ImageId{});
    }
    record(AmdGpu::NUM_COLOR_BUFFERS,
           state.depth_stencil_attachment.image_view ? db_desc.first : VideoCore::ImageId{});
}

RenderState Rasterizer::BeginRenderingFull(const GraphicsPipeline* pipeline) {
    attachment_feedback_loop = false;
    const auto& regs = liverpool->regs;
    const auto& key = pipeline->GetGraphicsKey();
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        scheduler.StageAccess(image->info.guest_address, image->info.guest_size, true);
        image->SetBackingSamples(key.color_samples[cb]);
        ASSERT(u32(image->backing->image.image_ci.samples) == key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            image->Transit(instance.IsAttachmentFeedbackLoopLayoutSupported()
                               ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                               : vk::ImageLayout::eGeneral,
                           vk::AccessFlagBits2::eColorAttachmentWrite, {}, {}, RenderBreak::Attachment);
            attachment_feedback_loop = true;
        } else {
            image->Transit(vk::ImageLayout::eColorAttachmentOptimal,
                           vk::AccessFlagBits2::eColorAttachmentWrite |
                               vk::AccessFlagBits2::eColorAttachmentRead,
                           desc.view_info.range, {}, RenderBreak::Attachment);
        }

        state.width = std::min<u32>(state.width, image->HostExtent(mip).width);
        state.height = std::min<u32>(state.height, image->HostExtent(mip).height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        image->usage.render_target = 1u;
        image->NoteTargetFrame(liverpool->flip_epoch);
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.first; image_id) {
        auto& desc = db_desc.second;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);
        ASSERT(u32(image.backing->image.image_ci.samples) == key.depth_samples);
        scheduler.StageAccess(image.info.guest_address, image.info.guest_size, true);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && regs.depth_control.stencil_enable && !desc.view_info.is_storage;
        const auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                              : vk::ImageLayout::eDepthReadOnlyOptimal;
        image.Transit(new_layout,
                      vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                          vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                      desc.view_info.range, {}, RenderBreak::Attachment);

        state.width = std::min<u32>(state.width, image.HostExtent().width);
        state.height = std::min<u32>(state.height, image.HostExtent().height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        // The guest may describe a stencil surface for a depth image the host created
        // without one (e.g. D32Sfloat); a stencil attachment there would only turn a
        // cleared depth pass into a loaded one.
        if (regs.depth_buffer.StencilValid() && image.info.props.has_stencil) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        image.usage.depth_target = true;
        image.NoteTargetFrame(liverpool->flip_epoch);
    } else {
        state.depth_stencil_attachment = {};
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }
    const bool has_attachments =
        state.depth_stencil_attachment.image_view ||
        std::any_of(state.color_attachments.begin(),
                    state.color_attachments.begin() + state.num_color_attachments,
                    [](const RenderAttachment& a) { return bool(a.image_view); });
    if (!has_attachments) {
        // Nothing bounds the pass but the scissor (draws that only write buffers); a
        // device-maximum render area makes the tiler bin a 16K x 16K surface.
        const bool offset = !regs.window_scissor.window_offset_disable;
        const s32 off_x = offset ? regs.window_offset.window_x_offset : 0;
        const s32 off_y = offset ? regs.window_offset.window_y_offset : 0;
        const s32 br_x = std::min({s32(regs.screen_scissor.bottom_right_x),
                                   s32(regs.window_scissor.bottom_right_x) + off_x,
                                   s32(regs.generic_scissor.bottom_right_x) + off_x});
        const s32 br_y = std::min({s32(regs.screen_scissor.bottom_right_y),
                                   s32(regs.window_scissor.bottom_right_y) + off_y,
                                   s32(regs.generic_scissor.bottom_right_y) + off_y});
        state.width = static_cast<u16>(std::clamp<s32>(br_x, 1, state.width));
        state.height = static_cast<u16>(std::clamp<s32>(br_y, 1, state.height));
    }
    if (scheduler.WantsPassDescription()) {
        // Targets of the pass as the guest set them: guest address, format, load (L) or
        // clear (C), and whether depth is only tested (ro) or also written (rw).
        std::string desc = fmt::format("{}x{}x{}", state.width, state.height, state.num_layers);
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            const auto& [image_id, d] = cb_descs[cb];
            if (!image_id || !state.color_attachments[cb].image_view)
                continue;
            const auto& image = texture_cache.GetImage(image_id);
            desc += fmt::format(" c{}={:#x}:{}:{}", cb, image.info.guest_address,
                                vk::to_string(image.info.pixel_format),
                                state.color_attachments[cb].is_clear ? 'C' : 'L');
            if (!image.IsScaled()) {
                // Why this target stays native under Internal Scale.
                const auto& plan = image.ScalePlan();
                desc += fmt::format(":native({},{:#x},{})", VideoCore::ScaleReasonName(plan.reason),
                                    plan.native_reason_mask,
                                    plan.native_why ? plan.native_why : "-");
            }
        }
        if (const auto& ds = state.depth_stencil_attachment; ds.image_view && db_desc.first) {
            const auto& image = texture_cache.GetImage(db_desc.first);
            const bool read_only = ds.image_layout == vk::ImageLayout::eDepthReadOnlyOptimal ||
                                   ds.image_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal;
            desc += fmt::format(" d={:#x}:{}:{}:{}", image.info.guest_address,
                                vk::to_string(image.info.pixel_format),
                                (ds.has_depth && ds.depth_clear) ? 'C' : 'L', read_only ? "ro" : "rw");
        }
        scheduler.SetPassDescription(std::move(desc), HostMarkersEnabled());
    }

    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = liverpool->last_cb_extent[0];
    const auto& mrt1_hint = liverpool->last_cb_extent[1];
    VideoCore::TextureCache::ImageDesc mrt0_desc{liverpool->regs.color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{liverpool->regs.color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 liverpool->regs.color_buffers[0].Address(),
                                 liverpool->regs.color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = liverpool->regs;

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->last_db_extent, false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->last_db_extent, true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));

    write_image.InheritCopyPlan(read_image);
    {
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_INFO(Render_Vulkan,
                     "DepthStencilCopy depth={} stencil={}: read uid {} {:#x} {}x{} scale {} fmt {} "
                     "-> write uid {} {:#x} {}x{} scale {} fmt {}",
                     is_depth, is_stencil, read_image.image_uid, read_image.info.guest_address,
                     read_image.HostExtent().width, read_image.HostExtent().height,
                     read_image.ScaleEighths(), vk::to_string(read_image.info.pixel_format),
                     write_image.image_uid, write_image.info.guest_address,
                     write_image.HostExtent().width, write_image.HostExtent().height,
                     write_image.ScaleEighths(), vk::to_string(write_image.info.pixel_format));
        }
    }
    if (read_image.ScaleEighths() != write_image.ScaleEighths()) {
        read_image.ForceNative("depth copy mismatch");
        write_image.ForceNative("depth copy mismatch");
    }
    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = liverpool->regs.depth_view.slice_start;
    sub_range.extent.layers = liverpool->regs.depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    // A transfer cannot run inside a render pass.
    scheduler.EndRendering(RenderBreak::ImageCopy);
    read_image.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead,
                       sub_range);
    write_image.Transit(vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite,
                        sub_range);

    auto aspect_mask = vk::ImageAspectFlags(0);
    if (is_depth) {
        aspect_mask |= vk::ImageAspectFlagBits::eDepth;
    }
    if (is_stencil) {
        aspect_mask |= vk::ImageAspectFlagBits::eStencil;
    }

    vk::ImageCopy region = {
        .srcSubresource =
            {
                .aspectMask = aspect_mask,
                .mipLevel = 0,
                .baseArrayLayer = sub_range.base.layer,
                .layerCount = sub_range.extent.layers,
            },
        .srcOffset = {0, 0, 0},
        .dstSubresource =
            {
                .aspectMask = aspect_mask,
                .mipLevel = 0,
                .baseArrayLayer = sub_range.base.layer,
                .layerCount = sub_range.extent.layers,
            },
        .dstOffset = {0, 0, 0},
        .extent = write_image.HostExtent(),
    };
    scheduler.CommandBuffer().copyImage(read_image.GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                                        write_image.GetImage(),
                                        vk::ImageLayout::eTransferDstOptimal, region);
    write_image.NoteWrite();
    // The copy is the image's content now: a write image created for it is Dirty (to be
    // uploaded from guest memory), and its first binding as a texture would otherwise replace
    // the copied depth with stale guest memory (MHR samples the copy as R32F right after).
    write_image.flags |= VideoCore::ImageFlagBits::GpuModified;
    write_image.flags &= ~VideoCore::ImageFlagBits::Dirty;

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        MissingContent::Overwrite(address, num_bytes);
        texture_cache.ClearMeta(address);
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        texture_cache.NoteBufferWrite(address, num_bytes);
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

// A depth target's HTILE holds one dword per 8x8 tile; its low four bits (zmask) are zero when
// every pixel of the tile holds the depth clear value. Titles clear depth by filling HTILE with
// such entries (FillBuffer) or by copying a template they prepared once over it. VR titles put
// permanently occluded tiles (zero depth range) for the area the lenses cannot show into that
// template; they only save work, so a plain depth clear is equivalent. Without this the depth
// target keeps the previous frame's values and geometry behind them disappears in 8x8 steps.
bool Rasterizer::TryHtileClear(VAddr address, VAddr src, u32 num_bytes) {
    namespace Diag = VideoCore::UploadDiagnostics;
    if (texture_cache.IsMeta(address) != VideoCore::TextureCache::MetaType::HTile) {
        return false;
    }
    Diag::htile_copies.fetch_add(1, std::memory_order_relaxed);
    if (Diag::htile_copy_off.load(std::memory_order_relaxed)) {
        return false;
    }
    if (buffer_cache.IsRegionGpuModified(src, num_bytes)) {
        // The template's current contents are on the GPU; guest memory may be stale.
        Diag::htile_copy_gpu_source.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto* words = std::bit_cast<const u32*>(src);
    u64 cleared = 0;
    u64 written = 0;
    for (u32 i = 0; i < num_bytes / sizeof(u32); ++i) {
        if (words[i] == 0) {
            continue; // padding past the end of the surface
        }
        ++written;
        cleared += (words[i] & 0xf) == 0;
    }
    if (cleared == 0 || cleared * 2 < written) {
        Diag::htile_copy_rejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Diag::htile_copy_clears.fetch_add(1, std::memory_order_relaxed);
    return texture_cache.ClearMeta(address);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    const MissingContent::ActionScope content_scope{liverpool->flip_epoch};
    // The host may read the source and write the destination below: deferred image
    // write-backs of either land first (a later one would overwrite the copied bytes).
    if (!src_gds) {
        texture_cache.WaitPendingWritebacks(src, num_bytes,
                                            VideoCore::UploadDiagnostics::WritebackReader::CpCopy);
    }
    if (!dst_gds) {
        texture_cache.WaitPendingWritebacks(dst, num_bytes,
                                            VideoCore::UploadDiagnostics::WritebackReader::CpCopy);
    }
    if (!dst_gds && !src_gds) {
        // Still copy the bytes below: shaders that read HTILE see the guest's data.
        TryHtileClear(dst, src, num_bytes);
    }
    if (!src_gds) {
        MissingContent::Read(src, num_bytes);
    }
    if (!dst_gds) {
        MissingContent::Overwrite(dst, num_bytes);
    }
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes,
                                          VideoCore::UploadDiagnostics::DirtySource::GpuCopy);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.InvalidateMemory(addr, size);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

bool Rasterizer::InvalidateMemoryFromWriteFault(VAddr addr, u64 size) {
    if (!IsMapped(addr, size)) {
        return false;
    }
    buffer_cache.InvalidateMemoryFromWriteFault(addr, size);
    // Images learn about CPU writes through the pages they watch. Once the buffer cache has
    // released the range, a page left without write watchers is tracked by no image, and the
    // texture cache lock, which the GPU thread takes for every texture lookup, can be skipped.
    // An image tracked concurrently adds its watcher before reading memory, under the same page
    // lock: the retried write then faults again on its protection or lands before that read.
    auto& watch = Core::gpu_watch_counters;
    const bool skip_unwatched =
        VideoCore::UploadDiagnostics::skip_unwatched_fault_textures.load(std::memory_order_relaxed);
    if (skip_unwatched && !page_manager.HasWriteWatchers(addr, size)) {
        watch.texture_invalidates_skipped.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    const auto start = std::chrono::steady_clock::now();
    texture_cache.InvalidateMemory(addr, size);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    watch.texture_invalidates.fetch_add(1, std::memory_order_relaxed);
    watch.texture_invalidate_ns.fetch_add(
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count(),
        std::memory_order_relaxed);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    // The readback writes GPU data to guest memory: it is no longer undefined pool memory.
    texture_cache.ReleaseUndefinedContent(addr, size);
    buffer_cache.ReadMemory(addr, size);
    return true;
}

size_t Rasterizer::ProcessDownloadImages(bool sync) {
    return texture_cache.ProcessDownloadImages(sync);
}

bool Rasterizer::AsyncDownloadsAllowed() {
    return texture_cache.AsyncDownloadsAllowed();
}

bool Rasterizer::HasPendingWritebacks() const {
    return texture_cache.HasPendingWritebacks();
}

void Rasterizer::WaitAllPendingWritebacks(VideoCore::UploadDiagnostics::WritebackReader reader) {
    texture_cache.WaitAllPendingWritebacks(reader);
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    // A descriptor can span a sparse reservation and cache zeros for its holes.
    // Invalidate that state when a pool commit/map supplies new physical pages.
    buffer_cache.InvalidateMapping(addr, size);
    texture_cache.UnmapMemory(addr, size);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::CommitPoolMemory(VAddr addr, u64 size) {
    // MapMemory, keeping the images a decommit of this range kept for a revival.
    buffer_cache.InvalidateMapping(addr, size);
    texture_cache.UnmapMemory(addr, size, true);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
    page_manager.OnGpuMap(addr, size);
    // The commit maps whichever free physical pages the pool has: the guest cannot rely on
    // their contents until it writes them, so render targets created there need no upload.
    texture_cache.MarkUndefinedContent(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    buffer_cache.InvalidateMemory(addr, size);
    buffer_cache.ForgetGpuWrites(addr, size);
    texture_cache.UnmapMemory(addr, size);
    page_manager.OnGpuUnmap(addr, size);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::DecommitPoolMemory(VAddr addr, u64 size) {
    {
        Common::Profiler::Scope scope{"PoolDecommit.BufferInvalidate"};
        buffer_cache.InvalidateMemory(addr, size);
        buffer_cache.ForgetGpuWrites(addr, size);
    }
    {
        Common::Profiler::Scope scope{"PoolDecommit.TextureDecommit"};
        texture_cache.DecommitMemory(addr, size);
    }
    {
        Common::Profiler::Scope scope{"PoolDecommit.PageUnmap"};
        page_manager.OnGpuUnmap(addr, size);
    }
    {
        Common::Profiler::Scope scope{"PoolDecommit.MappedRanges"};
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed) const {
    UpdateViewportScissorState();
    UpdateDepthStencilState();
    UpdatePrimitiveState(is_indexed);
    UpdateRasterizationState();
    UpdateColorBlendingState(pipeline);

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.Commit(instance, scheduler.CommandBuffer());
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = liverpool->regs;

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto depth_range = AmdGpu::BuildDepthRangeEmulation(
        regs, instance.IsDepthRangeUnrestrictedSupported());
    const auto& vp_ctl = regs.viewport_control;
    // A shader's ViewportIndex names a register slot, not a position among the enabled ones:
    // disabled slots below the last enabled one stay in the list, empty, so that the slots
    // after them keep their index (PSVR titles can put each eye in a slot of its own).
    u32 viewport_count = 0;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        if (regs.viewports[i].xscale != 0) {
            viewport_count = i + 1;
        }
    }
    for (u32 i = 0; i < viewport_count; i++) {
        const auto& vp = regs.viewports[i];
        if (vp.xscale == 0) {
            viewports.push_back({.width = 1.f, .height = 1.f, .minDepth = 0.f, .maxDepth = 1.f});
            scissors.push_back({.offset = {0, 0}, .extent = {0, 0}});
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (depth_range.enabled) {
            const auto& transform = depth_range.viewports[viewports.size()];
            viewport.minDepth = transform.min_depth;
            viewport.maxDepth = transform.max_depth;
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            viewport.x = xoffset - xscale;
            viewport.y = yoffset - yscale;
            viewport.width = xscale * 2.0f;
            viewport.height = yscale * 2.0f;
        }

        const float scale = float(render_scale_eighths) / 8.f;
        viewport.x *= scale;
        viewport.y *= scale;
        viewport.width *= scale;
        viewport.height *= scale;
        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        const s32 left = std::max(0, s32(std::floor(vp_scsr.top_left_x * scale)));
        const s32 top = std::max(0, s32(std::floor(vp_scsr.top_left_y * scale)));
        const s32 right = s32(std::ceil((vp_scsr.top_left_x + vp_scsr.GetWidth()) * scale));
        const s32 bottom = s32(std::ceil((vp_scsr.top_left_y + vp_scsr.GetHeight()) * scale));
        scissors.push_back({
            .offset = {left, top},
            .extent = {u32(std::max(0, right - left)), u32(std::max(0, bottom - top))},
        });
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::TraceAction(AmdGpu::Pm4Trace::ActionKind kind,
                             std::span<const Shader::Info* const> stages,
                             const RenderState* state, u32 p0, u32 p1, u32 p2, u32 p3, u64 p4) {
    using namespace AmdGpu::Pm4Trace;
    auto& a = trace_action;
    a.Clear();
    a.kind = kind;
    a.p0 = p0;
    a.p1 = p1;
    a.p2 = p2;
    a.p3 = p3;
    a.p4 = p4;
    // Guest-level resources from the sharps this pipeline resolved for this action.
    for (const auto* stage : stages) {
        if (!stage)
            continue;
        const u32 s = static_cast<u32>(stage->sw_stage);
        a.stages.push_back({s, 0, stage->pgm_hash, stage->pgm_base});
        if (stage->pgm_base && WantShader(stage->pgm_hash)) {
            // Same code span the pipeline cache hashed (binary info length).
            const auto* code = reinterpret_cast<const u32*>(stage->pgm_base);
            const auto& bininfo = AmdGpu::SearchBinaryInfo(code);
            NoteShader(stage->pgm_hash, stage->pgm_base, s,
                       {code, bininfo.length / sizeof(u32)});
        }
        for (const auto& image : stage->images) {
            const auto sharp = image.GetSharp(*stage);
            const u32 flags = (image.is_written ? 1u : 0u) | (image.is_atomic ? 2u : 0u) |
                              (image.is_depth ? 4u : 0u) | (image.is_array ? 8u : 0u) |
                              (image.requires_native_scale ? 16u : 0u);
            a.images.push_back({s, flags, sharp.Address(), static_cast<u32>(sharp.width + 1),
                                static_cast<u32>(sharp.height + 1),
                                static_cast<u32>(sharp.depth + 1), sharp.NumLevels(),
                                static_cast<u32>(sharp.GetDataFmt()),
                                static_cast<u32>(sharp.GetNumberFmt()),
                                static_cast<u32>(sharp.GetType()),
                                static_cast<u32>(sharp.tiling_index)});
        }
        for (const auto& buffer : stage->buffers) {
            if (buffer.IsSpecial())
                continue;
            const auto sharp = buffer.GetSharp(*stage);
            const u32 flags = (buffer.is_written ? 1u : 0u) | (buffer.is_formatted ? 2u : 0u);
            a.buffers.push_back({s, flags, static_cast<u64>(sharp.base_address), sharp.GetSize(),
                                 sharp.GetStride()});
        }
    }
    // Host targets of the pass this draw renders into (scale as actually allocated).
    if (state) {
        for (u32 cb = 0; cb < state->num_color_attachments; ++cb) {
            const auto& [image_id, desc] = cb_descs[cb];
            if (!image_id || !state->color_attachments[cb].image_view)
                continue;
            const auto& image = texture_cache.GetImage(image_id);
            a.targets.push_back({cb, state->color_attachments[cb].is_clear ? 1u : 0u,
                                 image.info.guest_address, image.info.size.width,
                                 image.info.size.height, image.info.resources.layers,
                                 static_cast<u32>(image.info.pixel_format), image.ScaleEighths(),
                                 0});
        }
        if (const auto& ds = state->depth_stencil_attachment; ds.image_view && db_desc.first) {
            const auto& image = texture_cache.GetImage(db_desc.first);
            const bool read_only = ds.image_layout == vk::ImageLayout::eDepthReadOnlyOptimal ||
                                   ds.image_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal;
            a.targets.push_back({8, (ds.has_depth && ds.depth_clear ? 1u : 0u) |
                                        (read_only ? 2u : 0u) | (ds.has_stencil ? 4u : 0u),
                                 image.info.guest_address, image.info.size.width,
                                 image.info.size.height, image.info.resources.layers,
                                 static_cast<u32>(image.info.pixel_format), image.ScaleEighths(),
                                 0});
        }
    }
    NoteAction(a);
}

void Rasterizer::InsertDrawTag(const GraphicsPipeline* pipeline, bool is_indexed, bool indirect,
                               std::string_view kind, bool with_textures) {
    // Enough to identify a draw from a capture: shader hashes, geometry size, depth
    // state and the guest textures it samples (address:WxH:format). The hashes name the
    // shader dumps (<stage>_<hash>_<perm>.bin) that tools/gcn-disasm --hash decodes.
    const auto& regs = liverpool->regs;
    std::string tag{kind};
    static constexpr std::array<const char*, 5> stage_names{"ps", "hs", "ds", "vs", "gs"};
    for (u32 i = 0; const auto* info : pipeline->GetStages()) {
        if (info)
            tag += fmt::format(" {}=0x{:x}", i < stage_names.size() ? stage_names[i] : "s", info->pgm_hash);
        ++i;
    }
    tag += fmt::format(" {}{} count={} inst={} prim={}", indirect ? "indirect-" : "",
                       is_indexed ? "indexed" : "auto", regs.num_indices,
                       regs.num_instances.NumInstances(), static_cast<u32>(regs.primitive_type));
    tag += fmt::format(" depth={}{}", regs.depth_control.depth_enable ? "test" : "off",
                       regs.depth_control.depth_write_enable ? "+write" : "");
    if (kind != "shadps4.draw") {
        tag += " reason=pipeline-building";
    }
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (col_buf && regs.color_target_mask.GetMask(cb)) {
            tag += fmt::format(" mrt{}={:#x}:{}", cb, col_buf.Address(),
                               static_cast<u32>(col_buf.GetDataFmt()));
        }
    }
    if (regs.depth_buffer.DepthValid()) {
        tag += fmt::format(" zbuf={:#x}", regs.depth_buffer.DepthAddress());
    }
    u32 shown = 0;
    for (const auto& image_id : bound_images) {
        if (!with_textures)
            break;
        if (shown++ == 8) {
            tag += " tex=...";
            break;
        }
        const auto& image = texture_cache.GetImage(image_id);
        tag += fmt::format(" tex={:#x}:{}x{}:{}", image.info.guest_address, image.info.size.width,
                           image.info.size.height, vk::to_string(image.info.pixel_format));
    }
    scheduler.Label(tag);
}

void Rasterizer::InsertDroppedDrawTag(bool is_indexed, bool indirect) {
    // A draw the emulator does not execute at all: visible in a capture as a label only.
    const auto& regs = liverpool->regs;
    std::string tag = fmt::format("shadps4.draw.dropped reason=\"{}\"", pipeline_cache.RejectReason());
    static constexpr std::array<std::pair<u32, const char*>, 6> stages{
        {{0, "ps"}, {1, "vs"}, {2, "gs"}, {3, "es"}, {4, "hs"}, {5, "ls"}}};
    for (const auto& [index, name] : stages) {
        if (!regs.stage_enable.IsStageEnabled(index))
            continue;
        if (const auto* pgm = regs.ProgramForStage(index); pgm && pgm->Address<u32*>())
            tag += fmt::format(" {}@{:#x}", name, pgm->Address<VAddr>());
    }
    tag += fmt::format(" {}{} count={} inst={} prim={} vgt_stages={:#x} gs_onchip={} strmout={:#x}",
                       indirect ? "indirect-" : "", is_indexed ? "indexed" : "auto",
                       regs.num_indices, regs.num_instances.NumInstances(),
                       static_cast<u32>(regs.primitive_type), u32(regs.stage_enable.raw),
                       u32(regs.vgt_gs_mode.onchip), u32(regs.vgt_strmout_config.raw));
    scheduler.Label(tag);
}

void Rasterizer::InsertDispatchTag(const Shader::Info& cs, const AmdGpu::ComputeProgram& program,
                                   bool indirect) {
    // Shader hash (names the dump for tools/gcn-disasm --hash), group counts and the guest
    // buffers it reads (R) / writes (W) as address+size.
    std::string tag = fmt::format("shadps4.dispatch cs=0x{:x} local={}x{}x{}", cs.pgm_hash,
                                  program.num_thread_x.full, program.num_thread_y.full,
                                  program.num_thread_z.full);
    if (indirect)
        tag += " indirect";
    else
        tag += fmt::format(" groups={}x{}x{}", program.dim_x, program.dim_y, program.dim_z);
    u32 shown = 0;
    for (const auto& desc : cs.buffers) {
        if (desc.IsSpecial())
            continue;
        if (shown++ == 12) {
            tag += " buf=...";
            break;
        }
        const auto vsharp = desc.GetSharp(cs);
        tag += fmt::format(" buf={}{:#x}+{:#x}", desc.is_written ? 'W' : 'R', vsharp.base_address,
                           vsharp.GetSize());
    }
    shown = 0;
    for (const auto& desc : cs.images) {
        if (shown++ == 8) {
            tag += " img=...";
            break;
        }
        const auto tsharp = desc.GetSharp(cs);
        tag += fmt::format(" img={}{:#x}:{}x{}", desc.is_written ? 'W' : 'R', tsharp.Address(),
                           tsharp.width + 1, tsharp.height + 1);
    }
    scheduler.Label(tag);
}

bool Rasterizer::HostMarkersEnabled() const {
    // The setting as read at construction: EmulatorSettings takes a global lock and copies a
    // shared pointer on each use, and this is asked several times per draw.
    return host_markers_enabled || VideoCore::IsRenderDocLoaded() ||
           instance.GpuReshapeAdapter().IsActive();
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    if ((from_guest && !guest_markers_enabled) ||
        (!from_guest && !HostMarkersEnabled())) {
        return;
    }
    const auto label = !from_guest && diagnostic_packet.submission ? fmt::format(
        "shadps4.pm4 {} generation={} guest_flip_id={} submission_id={} queue_id={} packet_va={}",
        str, instance.DiagnosticGeneration(), diagnostic_packet.frame ? std::to_string(diagnostic_packet.frame) : "unknown",
        diagnostic_packet.submission, diagnostic_packet.queue, diagnostic_packet.packet ? fmt::format("{:#x}", diagnostic_packet.packet) : "unknown") : std::string(str);
    scheduler.BeginMarker(label);
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    if ((from_guest && !guest_markers_enabled) ||
        (!from_guest && !HostMarkersEnabled())) {
        return;
    }
    scheduler.EndMarker();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    if ((from_guest && !guest_markers_enabled) ||
        (!from_guest && !HostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    if (!VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdInsertDebugUtilsLabelEXT) return;
    const std::string label(str);
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{.pLabelName = label.c_str()});
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    if ((from_guest && !guest_markers_enabled) ||
        (!from_guest && !HostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    if (!VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdInsertDebugUtilsLabelEXT) return;
    const std::string label(str);
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = label.c_str(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

} // namespace Vulkan
