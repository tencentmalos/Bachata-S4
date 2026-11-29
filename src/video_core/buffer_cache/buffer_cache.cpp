// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>
#include <unordered_set>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <magic_enum/magic_enum.hpp>
#include "common/alignment.h"
#include "common/profiler.h"
#include "core/memory.h"
#include "core/guest_write_watch.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_stats.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/page_heat.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_missing_content.h"
#include "video_core/replay/gpu_replay_recorder.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/upload_diagnostics.h"

#include <vk_mem_alloc.h>
#include "video_core/vma_diagnostics.h"
#include "core/emulator_settings.h"

namespace VideoCore {

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t STREAM_BUFFER_SIZE = 128_MB;

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

// Copies the staged stream buffer's host writes of one graphics submission into its device copy
// on the transfer queue; the graphics submission waits on the copy's timeline value. The stream
// buffer's tick watches keep a range of both copies untouched until the graphics submission that
// used it completes, which is after its copy completed.
class BufferCache::StagedStreamCopier {
public:
    StagedStreamCopier(const Vulkan::Instance& instance_, u32 family)
        : instance{instance_}, queue{instance_.GetTransferQueue()}, semaphore{instance_} {
        const auto device = instance.GetDevice();
        pool = Vulkan::Check<"create the stream copy command pool">(
            device.createCommandPoolUnique(vk::CommandPoolCreateInfo{
                .flags = vk::CommandPoolCreateFlagBits::eTransient |
                         vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
                .queueFamilyIndex = family,
            }));
        const auto buffers = Vulkan::Check<"allocate stream copy command buffers">(
            device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
                .commandPool = *pool,
                .level = vk::CommandBufferLevel::ePrimary,
                .commandBufferCount = static_cast<u32>(cmdbufs.size()),
            }));
        std::ranges::copy(buffers, cmdbufs.begin());
    }

    ~StagedStreamCopier() {
        try {
            semaphore.Wait(last_tick); // The command buffers go with the pool.
        } catch (...) {
            // A lost device runs nothing anymore.
        }
    }

    void Submit(StreamBuffer& stream, Vulkan::SubmitInfo& info) {
        const auto ranges = stream.TakeStagedRanges();
        if (ranges.empty()) {
            return;
        }
        const size_t slot = next++ % cmdbufs.size();
        semaphore.Wait(slot_ticks[slot]);
        const auto cmd = cmdbufs[slot];
        Vulkan::Check(cmd.begin(vk::CommandBufferBeginInfo{
            .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
        }));
        cmd.copyBuffer(stream.Staging().Handle(), stream.Handle(), ranges);
        Vulkan::Check(cmd.end());

        const u64 tick = semaphore.NextTick();
        const auto handle = semaphore.Handle();
        const vk::TimelineSemaphoreSubmitInfo timeline{
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &tick,
        };
        const vk::SubmitInfo submit{
            .pNext = &timeline,
            .commandBufferCount = 1,
            .pCommandBuffers = &cmd,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &handle,
        };
        {
            // Only the GPU command thread submits to this queue, but vkDeviceWaitIdle callers
            // (swapchain rebuilds) hold the queue mutex to synchronize every queue.
            Common::Profiler::Scope scope{"Buffer.StreamCopySubmit"};
            std::scoped_lock lock{instance.QueueMutex()};
            Vulkan::Check<"submit the stream copy">(queue.submit(submit));
        }
        semaphore.Submitted(tick);
        slot_ticks[slot] = last_tick = tick;
        // Waiting semaphores make the copy visible to every command of the submission.
        info.AddWait(handle, tick);

        u64 bytes = 0;
        for (const auto& range : ranges) {
            bytes += range.size;
        }
        constexpr auto o = std::memory_order_relaxed;
        UploadDiagnostics::stream_dma_submits.fetch_add(1, o);
        UploadDiagnostics::stream_dma_regions.fetch_add(ranges.size(), o);
        UploadDiagnostics::stream_dma_bytes.fetch_add(bytes, o);
    }

private:
    const Vulkan::Instance& instance;
    vk::Queue queue;
    Vulkan::Semaphore semaphore;
    vk::UniqueCommandPool pool;
    std::array<vk::CommandBuffer, 16> cmdbufs{};
    std::array<u64, 16> slot_ticks{};
    size_t next{};
    u64 last_tick{};
};

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

namespace {
/// Memory of the per-draw stream buffer. Diagnostic: "cached" (SHADPS4_STREAM_MEMORY, Android
/// debug.shadps4.stream_memory) uses host-cached coherent memory instead of the write-combined
/// default, to measure what the barriers after each streamed copy cost on unified memory.
MemoryType StreamMemoryType() {
    std::string value;
    if (const char* env = std::getenv("SHADPS4_STREAM_MEMORY")) {
        value = env;
    }
#if defined(__ANDROID__)
    char property[PROP_VALUE_MAX]{};
    if (value.empty() && __system_property_get("debug.shadps4.stream_memory", property) > 0) {
        value = property;
    }
#endif
    if (value == "cached") {
        LOG_INFO(Render_Vulkan, "Stream buffer: host-cached memory");
        return MemoryType::HostCached;
    }
    return MemoryType::Stream;
}
} // namespace

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, StreamMemoryType(), STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      memory_semaphore{instance} {
    // Streaming pages from the first frame (replays, A/B): SHADPS4_WATCH_STREAM=1|0, promotion
    // after SHADPS4_WATCH_STREAM_CYCLES=1|2|3 write cycles. At run time DebugBus
    // `upload_diag watch_stream on|off [cycles]`.
    if (const char* value = std::getenv("SHADPS4_WATCH_STREAM"); value && *value) {
        stream_pages.store(value[0] == '1');
    }
    if (const char* value = std::getenv("SHADPS4_WATCH_STREAM_CYCLES");
        value && value[0] >= '1' && value[0] <= '3') {
        stream_promote_cycles.store(static_cast<u32>(value[0] - '0'));
    }
    // Reuse of streamed copies within a window: SHADPS4_STREAM_REUSE / debug.shadps4.stream_reuse
    // =0|1; at run time `upload_diag stream_reuse on|off`.
    if (const char* value = std::getenv("SHADPS4_STREAM_REUSE"); value && *value) {
        StreamReuse::enabled.store(value[0] == '1');
    }
#ifdef __ANDROID__
    {
        char property[PROP_VALUE_MAX]{};
        if (__system_property_get("debug.shadps4.stream_reuse", property) > 0) {
            StreamReuse::enabled.store(property[0] == '1');
        }
    }
#endif
    LOG_INFO(Render_Vulkan, "Streamed copy reuse: {}",
             StreamReuse::enabled.load() ? "on" : "off");
    // The largest arena is the device's buffer size limit (some drivers, e.g. Qualcomm's, stay a
    // little under 4 GiB); pages are the largest power of two at most half of it.
    const u64 buffer_limit = instance.MaxBufferSize();
    max_arena_size = buffer_limit ? buffer_limit : u64{1} << (MAX_ARENA_PAGE_BITS + 1);
    if (instance.GetDriverID() == vk::DriverId::eQualcommProprietary) {
        // Adreno 740 driver 69e13475cb crashes (on the CPU, while recording) a vkCmdCopyBuffer
        // into a 2 GiB sparse buffer whose region reaches offset 2^31; 2047 MiB ones work.
        max_arena_size = std::min<u64>(max_arena_size, (u64{1} << 31) - 1);
    }
    arena_page_bits = static_cast<u32>(
        std::clamp<u64>(std::bit_width(max_arena_size / 2) - 1, MIN_ARENA_PAGE_BITS,
                        MAX_ARENA_PAGE_BITS));
    ASSERT_MSG((u64{2} << arena_page_bits) <= max_arena_size,
               "Device buffer size limit {:#x} is too small for sparse arenas", max_arena_size);
    const u64 arena_page_size = u64{1} << arena_page_bits;
    vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = arena_page_size,
        .usage = ARENA_USAGE,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    if (instance.UseSparseBackingAddresses()) {
        probe_ci.flags |= vk::BufferCreateFlagBits::eSparseAliased;
        probe_ci.usage &= ~vk::BufferUsageFlagBits::eShaderDeviceAddress;
    }
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = arena_page_size / block_size;
    blocks_per_arena_page_shift = arena_page_bits - block_shift;
    LOG_INFO(Render_Vulkan, "Sparse arenas: {} MiB pages, up to {} MiB, {} KiB blocks",
             arena_page_size >> 20, max_arena_size >> 20, block_size >> 10);
    arena_memory_type_bits = reqs.memoryTypeBits;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();

    const u64 num_blocks = u64{1} << (ADDRESS_SPACE_BITS - block_shift);
    fault_manager =
        std::make_unique<FaultManager>(instance, scheduler, *this, block_shift, num_blocks);
    if (EmulatorSettings.IsDirectMemoryAccessEnabled()) {
        EnsurePageTable();
    }
    for (const auto& [buffer, category] :
         std::initializer_list<std::pair<const Buffer*, const char*>>{
             {&stream_buffer, "buffer/stream-pool"}, {&gds_buffer, "buffer/gds"}}) {
        VmaDiagnostics::Tag(instance.GetAllocator(), buffer->buffer.allocation, category);
    }
    if (instance.IsDiscrete()) {
        host_stream_buffer.emplace(instance, scheduler, MemoryType::HostUncached,
                                   STREAM_BUFFER_SIZE / 2);
        VmaDiagnostics::Tag(instance.GetAllocator(), host_stream_buffer->buffer.allocation,
                            "buffer/stream-pool-host");
        LOG_INFO(Render_Vulkan, "Discrete GPU: streamed data in host memory ({} MiB)",
                 host_stream_buffer->SizeBytes() >> 20);
    }
    if (const auto transfer_family = instance.GetTransferQueueFamilyIndex()) {
        const std::array families{instance.GetGraphicsQueueFamilyIndex(), *transfer_family};
        staged_stream_buffer.emplace(instance, scheduler, STREAM_BUFFER_SIZE / 2, families,
                                     StreamBuffer::Staged{});
        VmaDiagnostics::Tag(instance.GetAllocator(), staged_stream_buffer->buffer.allocation,
                            "buffer/stream-pool-dma");
        VmaDiagnostics::Tag(instance.GetAllocator(),
                            staged_stream_buffer->Staging().buffer.allocation,
                            "buffer/stream-pool-dma-host");
        staged_copier = std::make_unique<StagedStreamCopier>(instance, *transfer_family);
        LOG_INFO(Render_Vulkan,
                 "Discrete GPU: streamed data copied into VRAM on transfer queue family {} "
                 "({} MiB)",
                 *transfer_family, staged_stream_buffer->SizeBytes() >> 20);
    }
    VerifySparseResidency();
}

void BufferCache::SubmitStagedStream(Vulkan::SubmitInfo& info) {
    // Also when another stream buffer is selected now: ranges written earlier in this
    // submission (and by holders of the staged buffer, e.g. the tile manager) still need it.
    if (staged_copier) {
        staged_copier->Submit(*staged_stream_buffer, info);
    }
}

BufferCache::~BufferCache() {
    // Sparse arena backing is allocated outside VMA and lives as long as the cache; residency
    // only grows. Free it here: on Android every session of a process shares the driver's KGSL
    // file, so memory left allocated is never reclaimed (Bloodborne GPU replay on the AYN Thor:
    // about 625 MiB per session, lmkd killed the third). The arenas are idle by now; their
    // buffers are destroyed first.
    pending_binds.clear();
    arenas.clear();
    resident_allocations.clear();
}

BufferCache::ResidentAllocation BufferCache::AllocateResidentMemory(u64 size) {
    const auto device = instance.GetDevice();
    ResidentAllocation allocation;
    vk::MemoryAllocateInfo info{.allocationSize = size, .memoryTypeIndex = arena_memory_type_index};
    const vk::MemoryAllocateFlagsInfo flags{.flags = vk::MemoryAllocateFlagBits::eDeviceAddress};
    if (instance.UseSparseBackingAddresses()) {
        // Give the same physical pages a replayable BDA without requesting a fixed VA for a
        // sparse KGSL object. Only resident bytes need an address buffer.
        allocation.address_buffer = Vulkan::Check<"create sparse backing address buffer">(
            device.createBufferUnique({.size = size,
                                       .usage = vk::BufferUsageFlagBits::eStorageBuffer |
                                                vk::BufferUsageFlagBits::eShaderDeviceAddress |
                                                vk::BufferUsageFlagBits::eTransferSrc}));
        const auto reqs = device.getBufferMemoryRequirements(*allocation.address_buffer);
        info.memoryTypeIndex =
            FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                           reqs.memoryTypeBits & arena_memory_type_bits)
                .value();
        info.allocationSize = std::max<vk::DeviceSize>(size, reqs.size);
        info.pNext = &flags;
    }
    allocation.memory =
        Vulkan::Check<"allocate sparse backing memory">(device.allocateMemoryUnique(info));
    if (allocation.address_buffer) {
        Vulkan::Check<"bind sparse backing address buffer">(
            device.bindBufferMemory(*allocation.address_buffer, *allocation.memory, 0));
        allocation.address = device.getBufferAddress({.buffer = *allocation.address_buffer});
        ASSERT_MSG(allocation.address, "Sparse backing has no buffer device address");
    }
    return allocation;
}

void BufferCache::VerifySparseResidency() {
    // Some drivers report sparse residency and accept binds without making the bound memory
    // reachable (the R8 Turnip build on KGSL): every arena access would then read zeros and the
    // game renders nothing. One block is checked through the GPU so such a driver fails here.
    constexpr u64 PatternSize = 256;
    const auto device = instance.GetDevice();
    const auto backing = AllocateResidentMemory(block_size);
    const Buffer probe{instance, 0, block_size, MemoryType::Sparse, "Sparse residency check"};
    const vk::SparseMemoryBind bind = {
        .resourceOffset = 0,
        .size = block_size,
        .memory = *backing.memory,
    };
    const vk::SparseBufferMemoryBindInfo buffer_bind = {
        .buffer = probe.Handle(),
        .bindCount = 1,
        .pBinds = &bind,
    };
    const auto fence = Vulkan::Check<"create sparse check fence">(device.createFenceUnique({}));
    {
        std::scoped_lock lock{instance.QueueMutex()};
        Vulkan::Check<"bind the sparse check block">(instance.GetGraphicsQueue().bindSparse(
            vk::BindSparseInfo{.bufferBindCount = 1, .pBufferBinds = &buffer_bind}, *fence));
    }
    Vulkan::Check<"wait for the sparse check bind">(
        device.waitForFences(*fence, vk::True, std::numeric_limits<u64>::max()));

    // Both ends of the block, written from a pattern and read back.
    const auto upload = staging_pool.Request(PatternSize, MemoryType::HostUncached);
    const auto download = staging_pool.Request(PatternSize * 2, MemoryType::HostCached);
    for (u64 i = 0; i < PatternSize; ++i) {
        upload.mapped[i] = static_cast<u8>(i * 7 + 3);
    }
    upload.Flush();
    std::memset(download.mapped, 0, PatternSize * 2);
    download.Flush();
    const std::array<vk::BufferCopy, 2> writes = {{
        {upload.offset, 0, PatternSize},
        {upload.offset, block_size - PatternSize, PatternSize},
    }};
    const std::array<vk::BufferCopy, 2> reads = {{
        {0, download.offset, PatternSize},
        {block_size - PatternSize, download.offset + PatternSize, PatternSize},
    }};
    runtime.CopyBuffer(upload.buffer, &probe, writes);
    if (backing.address_buffer) {
        runtime.FlushBarriers();
        const vk::MemoryBarrier visible{.srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                                        .dstAccessMask = vk::AccessFlagBits::eTransferRead};
        const auto cmd = scheduler.CommandBuffer();
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                            vk::PipelineStageFlagBits::eTransfer, {}, visible, {}, {});
        cmd.copyBuffer(*backing.address_buffer, download.buffer->Handle(), reads);
    } else {
        runtime.CopyBuffer(&probe, download.buffer, reads);
    }
    runtime.FlushBarriers();
    static constexpr vk::MemoryBarrier HostRead = {
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eHostRead,
    };
    scheduler.CommandBuffer().pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                              vk::PipelineStageFlagBits::eHost, {}, HostRead, {},
                                              {});
    scheduler.Finish();
    download.Invalidate();

    u64 mismatches = 0;
    for (u64 i = 0; i < PatternSize * 2; ++i) {
        mismatches += download.mapped[i] != upload.mapped[i % PatternSize];
    }
    if (mismatches != 0) {
        const auto message = fmt::format(
            "The Vulkan driver ({}) accepts sparse buffer binds but {} of {} bytes written through "
            "a bound {} KiB block did not read back: sparse residency does not work, and the "
            "buffer cache depends on it. On Android select the mainline Turnip driver.",
            instance.GetModelName(), mismatches, PatternSize * 2, block_size >> 10);
        LOG_CRITICAL(Render_Vulkan, "{}", message);
        throw std::runtime_error(message);
    }
    LOG_INFO(Render_Vulkan, "Sparse residency check passed ({} KiB blocks)", block_size >> 10);
}

u64 BufferCache::ArenaResidentBytes() const {
    u64 bytes{};
    for (const auto& range : resident_ranges) {
        bytes += (range.end - range.start) << block_shift;
    }
    return bytes;
}

void BufferCache::AppendMemoryDiagnostics(std::ostream& out) {
    const auto allocation_size = [&](const Buffer& buffer) -> u64 {
        if (!buffer.buffer.allocation) {
            return 0;
        }
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(instance.GetAllocator(), buffer.buffer.allocation, &info);
        return info.size;
    };
    u64 arena_va_bytes{}, resident_bytes{}, resident_ranges_count{};
    for (const auto& arena : arenas) {
        arena_va_bytes += arena.size_bytes;
    }
    u64 resident_mapped_bytes{};
    for (const auto& range : resident_ranges) {
        const u64 bytes = (range.end - range.start) << block_shift;
        resident_bytes += bytes;
        ++resident_ranges_count;
        if (mapped_bytes_query) {
            // Block indices are guest addresses shifted by the block size.
            resident_mapped_bytes += mapped_bytes_query(range.start << block_shift, bytes);
        }
    }
    // Arena residency is allocated outside VMA, so it is reported here rather than in the VMA
    // categories.
    out << "guest_arena_count=" << arenas.size() << " guest_arena_va_bytes=" << arena_va_bytes
        << " guest_arena_resident_bytes=" << resident_bytes
        << " guest_arena_resident_ranges=" << resident_ranges_count
        << " guest_arena_resident_unmapped_bytes="
        << (mapped_bytes_query ? resident_bytes - resident_mapped_bytes : 0)
        << " sparse_block_bytes=" << block_size
        << " arena_page_bytes=" << (u64{1} << arena_page_bits)
        << " max_arena_bytes=" << max_arena_size << " arena_migrations=" << arena_migrations
        << "\n";
    out << "utility_buffer_allocation_bytes="
        << allocation_size(stream_buffer) + allocation_size(gds_buffer) +
               (bda_pagetable_buffer ? allocation_size(*bda_pagetable_buffer) : 0)
        << "\n";
    out << "stream_requested_bytes=" << stream_buffer.SizeBytes() << " bda_page_table_requested_bytes="
        << (bda_pagetable_buffer ? bda_pagetable_buffer->SizeBytes() : 0) << "\n";
    const auto& watch = Core::gpu_watch_counters;
    constexpr auto o = std::memory_order_relaxed;
    out << "gpu_watch watch_calls=" << watch.watch_calls.load(o)
        << " watch_pages=" << watch.watch_pages.load(o)
        << " release_calls=" << watch.release_calls.load(o)
        << " release_pages=" << watch.release_pages.load(o)
        << " syscalls=" << watch.syscalls.load(o)
        << " predicted_pages=" << watch.predicted_pages.load(o) << "\n";
    out << "hle_guest_copy mirror_regions=" << watch.hle_mirror_regions.load(o)
        << " mirror_bytes=" << watch.hle_mirror_bytes.load(o)
        << " commit_regions=" << watch.hle_commit_regions.load(o)
        << " commit_bytes=" << watch.hle_commit_bytes.load(o) << "\n";
    const u64 overwrites = watch.gpu_data_overwrites.load(o);
    out << "gpu_data_overwrites=" << overwrites
        << " (CPU writes to GPU-written pages with readbacks off; first:";
    for (u64 i = 0; i < std::min<u64>(overwrites, watch.gpu_data_overwrite_addrs.size()); ++i) {
        out << fmt::format(" {:#x}", watch.gpu_data_overwrite_addrs[i].load(o));
    }
    out << "; recent:";
    const u64 recent = std::min<u64>(overwrites, watch.gpu_data_overwrite_recent.size());
    for (u64 i = 0; i < recent; ++i) {
        const u64 slot = (overwrites - recent + i) % watch.gpu_data_overwrite_recent.size();
        out << fmt::format(" {:#x}", watch.gpu_data_overwrite_recent[slot].load(o));
    }
    out << ")\n";
    out << "stream copies=" << stream_copies << " bytes=" << stream_bytes
        << " sizes<=256/1K/4K/more=" << stream_sizes[0] << "/" << stream_sizes[1] << "/"
        << stream_sizes[2] << "/" << stream_sizes[3]
        << " max=" << UploadDiagnostics::stream_max.load(o) << " host_memory="
        << (host_stream_buffer && UploadDiagnostics::stream_host.load(o)) << "\n";
    out << "stream_reuse enabled=" << StreamReuse::enabled.load(o) << " reused=" << stream_reuses
        << " bytes=" << stream_reuse_bytes << " misses empty/tick/window/memory="
        << stream_reuse_misses[0] << "/" << stream_reuse_misses[1] << "/"
        << stream_reuse_misses[2] << "/" << stream_reuse_misses[3] << "\n";
    out << "arena_uploads calls=" << arena_uploads.calls << " bytes=" << arena_uploads.bytes
        << " regions=" << arena_uploads.regions << " written=" << arena_uploads.written
        << " binding<=16K/64K/256K/more=" << arena_uploads.binding_sizes[0] << "/"
        << arena_uploads.binding_sizes[1] << "/" << arena_uploads.binding_sizes[2] << "/"
        << arena_uploads.binding_sizes[3] << "\n";
    out << "stream_dma available=" << bool(staged_copier)
        << " selected=" << (staged_stream_buffer && UploadDiagnostics::stream_dma.load(o))
        << " submits=" << UploadDiagnostics::stream_dma_submits.load(o)
        << " regions=" << UploadDiagnostics::stream_dma_regions.load(o)
        << " bytes=" << UploadDiagnostics::stream_dma_bytes.load(o) << "\n";
    out << "stream_read_cache enabled=" << Core::MemoryManager::read_cache_enabled.load(o)
        << " hits=" << stream_read_cache.hits << " misses=" << stream_read_cache.misses << "\n";
    const auto& kept = memory_tracker->Keeper().GetCounters();
    out << "gpu_byte_keeper enabled=" << GpuByteKeeper::enabled.load(o)
        << " kept_pages=" << kept.kept_pages.load(o) << " taken_pages=" << kept.taken_pages.load(o)
        << " evicted_pages=" << kept.evicted_pages.load(o)
        << " kept_uploads=" << kept.kept_uploads.load(o)
        << " cpu_rewritten_bytes=" << kept.cpu_rewritten.load(o)
        << " split_fallbacks=" << kept.split_fallbacks.load(o) << "\n";
}

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size) {
    // A faulting CPU must not read renderer-owned structures. Published tracker regions are
    // stable; absent/unwatched pages are no-ops.
    memory_tracker->InvalidateRegion(
        device_addr, size, [this, device_addr, size] { ReadMemory(device_addr, size, true); });
}

void BufferCache::InvalidateMemoryFromWriteFault(VAddr device_addr, u64 size) {
    const size_t predicted = memory_tracker->InvalidateRegionFromWriteFault(
        device_addr, size, [this, device_addr, size] { ReadMemory(device_addr, size, true); });
    if (predicted) {
        Core::gpu_watch_counters.predicted_pages.fetch_add(predicted, std::memory_order_relaxed);
    }
}

void BufferCache::InvalidateMapping(VAddr device_addr, u64 size) {
    memory_tracker->InvalidateMapping(device_addr, size);
    memory_tracker->Keeper().Forget(device_addr, size);
}

void BufferCache::ForgetGpuWrites(VAddr device_addr, u64 size) {
    memory_tracker->Keeper().Forget(device_addr, size);
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write) {
    // The faulting CPU thread waits here for the GPU command thread to download the data.
    Common::Profiler::Scope scope{"Buffer.WaitCpuReadback"};
    // A readback the command processor runs inline happens again in a replay by itself.
    const bool queued = !liverpool->IsGpuThread();
    liverpool->SendCommand<true>([this, device_addr, size, is_write, queued] {
        if (queued && VideoCore::Replay::CaptureHooksActive()) [[unlikely]] {
            VideoCore::Replay::Recorder::Instance().OnCommand(
                {static_cast<u32>(VideoCore::Replay::CommandKind::Readback), 0, 0,
                 is_write ? 1u : 0u, 0, device_addr, size});
        }
        // The CPU is about to read GPU-written data.
        Vulkan::MissingContent::CheckEscape(Vulkan::MissingContent::Escape::Readback, device_addr,
                                            size);
        const u32 first_block = device_addr >> block_shift;
        const u32 last_block = (device_addr + size - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);

        // GPU-modified ranges come as many small scattered islands,
        // so the download is widened to a window around the request. It stays within the pages
        // the arena owns: a page taken over by a newer arena is only reached through that one.
        const u64 WindowSize =
            u64{UploadDiagnostics::readback_window_kib.load(std::memory_order_relaxed)} * 1024;
        VAddr arena_start = device_addr >> arena_page_bits << arena_page_bits;
        while (arena_start > arena->cpu_addr &&
               address_space[(arena_start - 1) >> arena_page_bits] == arena) {
            arena_start -= u64{1} << arena_page_bits;
        }
        VAddr arena_end = (((device_addr + size - 1) >> arena_page_bits) + 1) << arena_page_bits;
        while (arena_end < arena->cpu_addr + arena->size_bytes &&
               address_space[arena_end >> arena_page_bits] == arena) {
            arena_end += u64{1} << arena_page_bits;
        }
        const VAddr window_start =
            std::max<VAddr>(Common::AlignDown(device_addr, WindowSize), arena_start);
        const VAddr window_end = std::min<VAddr>(
            std::max<VAddr>(window_start + WindowSize, device_addr + size), arena_end);
        Common::Profiler::Counter("Buffer.ReadbackAddress", static_cast<int64_t>(device_addr));
        Common::Profiler::Counter("Buffer.ReadbackWrite", is_write);
        Common::Profiler::Counter("Buffer.ReadbackQueued", queued);
        Common::Profiler::Counter("Buffer.ReadbackWindowBytes", window_end - window_start);
        DownloadMemory(arena, window_start, window_end - window_start);
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
    });
}

void BufferCache::WriteBackGpuModified() {
    // DownloadMemory subtracts from the set while this walks it.
    std::vector<std::pair<VAddr, VAddr>> ranges;
    gpu_modified_ranges.ForEach([&](VAddr start, VAddr end) { ranges.emplace_back(start, end); });
    // SynchronizeMemory takes a u32 size.
    constexpr u64 MaxChunk = 256_MB;
    for (const auto& [start, end] : ranges) {
        for (VAddr address = start; address < end;) {
            const u64 page = address >> arena_page_bits;
            const VAddr chunk_end = std::min<VAddr>(
                {end, (page + 1) << arena_page_bits, address + MaxChunk});
            if (const Buffer* arena = address_space[page]) {
                // With readbacks off the CPU may have written over GPU bytes since; upload
                // those first so the download returns the merged contents.
                SynchronizeMemory(arena, address, static_cast<u32>(chunk_end - address), false,
                                  false);
                DownloadMemory(arena, address, chunk_end - address);
            }
            address = chunk_end;
        }
    }
}

std::vector<u8> BufferCache::ReadGds() {
    scheduler.Finish();
    gds_buffer.Invalidate(0, GDS_BUFFER_SIZE);
    const auto data = gds_buffer.mapped_data;
    return {data.begin(), data.begin() + std::min<size_t>(data.size(), GDS_BUFFER_SIZE)};
}

void BufferCache::WriteGds(std::span<const u8> data) {
    scheduler.Finish();
    const size_t size = std::min({data.size(), gds_buffer.mapped_data.size(), GDS_BUFFER_SIZE});
    std::memcpy(gds_buffer.mapped_data.data(), data.data(), size);
    gds_buffer.Flush(0, size);
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size) {
    boost::container::small_vector<vk::BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
    });
    if (total_size_bytes == 0) {
        return;
    }
    // A synchronous GPU drain: the CPU touched memory the GPU wrote.
    Common::Profiler::Scope scope{"Buffer.CpuReadback"};
    Common::Profiler::Counter("Buffer.CpuReadbackBytes", static_cast<int64_t>(total_size_bytes));
    const auto download = staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    runtime.CopyBuffer(arena, download.buffer, copies);
    scheduler.Finish();

    download.buffer->Invalidate(download.offset, download.size);
    const Core::GuestWriteWatch::Scope watch_scope{"buffer_download", arena_base};
    for (const auto& copy : copies) {
        auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
        memory->TryWriteBacking(dst_addr, download.mapped + (copy.dstOffset - download.offset),
                                copy.size);
        // Guest memory now holds these GPU bytes.
        memory_tracker->Keeper().Forget(arena_base + copy.srcOffset, copy.size);
    }
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
}

void BufferCache::BeginStreamReads() {
    if (stream_read_depth++ == 0 &&
        UploadDiagnostics::stream_lease.load(std::memory_order_relaxed)) {
        memory->LockReads(stream_read_cache);
    }
}

void BufferCache::EndStreamReads() {
    if (--stream_read_depth == 0 && stream_read_cache.locked) {
        memory->UnlockReads(stream_read_cache);
    }
}

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer) {
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    const u64 stream_max = std::min<u64>(
        STREAM_THRESHOLD, UploadDiagnostics::stream_max.load(std::memory_order_relaxed));
    if (!is_written && size <= stream_max && !IsRegionGpuModified(device_addr, size)) {
        Vulkan::MissingContent::Access(device_addr, size, false);
        texture_cache.WaitPendingWritebacks(device_addr, size,
                                            UploadDiagnostics::WritebackReader::BufferUpload);
        // Read after the write-backs above: the ones that ran changed the epoch.
        const u64 view = Core::MemoryManager::GuestViewEpoch();
        const u64 window = StreamReuse::window.load(std::memory_order_relaxed);
        const bool reuse = StreamReuse::enabled.load(std::memory_order_relaxed);
        if (reuse) {
            StreamReuse::Miss miss{};
            if (const auto* copy = stream_reuse.Find(
                    device_addr, size, {scheduler.CurrentTick(), window, view}, &miss)) {
                ++stream_reuses;
                stream_reuse_bytes += size;
                return {copy->buffer, copy->offset};
            }
            ++stream_reuse_misses[static_cast<size_t>(miss)];
        }
        ++stream_copies;
        stream_bytes += size;
        ++stream_sizes[size <= 256 ? 0 : size <= 1024 ? 1 : size <= 4096 ? 2 : 3];
        // A CPU snapshot taken now: later GPU writes to this range cannot affect the draw, so it
        // is not a pass dependency.
        StreamBuffer& stream = GetStreamBuffer();
        const auto [data, offset] = stream.Map(size, instance.UniformMinAlignment());
        if (UploadDiagnostics::stream_bounce.load(std::memory_order_relaxed)) {
            alignas(64) std::array<u8, STREAM_THRESHOLD> bounce;
            memory->CopySparseMemory(device_addr, bounce.data(), size, stream_read_cache);
            std::memcpy(data, bounce.data(), size);
        } else {
            memory->CopySparseMemory(device_addr, data, size, stream_read_cache);
        }
        stream.Commit();
        if (reuse) {
            // The tick the copy was committed in: Map may have submitted to make room.
            stream_reuse.Insert(device_addr, size, &stream, offset,
                                {stream.LastTick(), window, view});
        }
        if (AmdGpu::Pm4Stats::armed.load(std::memory_order_relaxed)) [[unlikely]] {
            AmdGpu::Pm4Stats::NoteStreamCopy(liverpool->diagnostic_guest_flip, device_addr, size,
                                             data);
        }
        return {&stream, offset};
    }
    return ObtainResidentBuffer(device_addr, size, is_written, is_texel_buffer);
}

std::pair<const Buffer*, u64> BufferCache::ObtainResidentBuffer(VAddr device_addr, u32 size,
                                                                bool is_written,
                                                                bool is_texel_buffer) {
    Vulkan::MissingContent::Access(device_addr, size, is_written);
    if (PageHeat::enabled.load(std::memory_order_relaxed)) [[unlikely]] {
        PageHeat::NoteResident(device_addr, size, liverpool->diagnostic_guest_flip);
    }
    // Pass dependency tracking: the draw being prepared reads/writes this GPU range.
    scheduler.StageAccess(device_addr, size, is_written);
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    if (is_written) {
        gpu_modified_ranges.Add(device_addr, size);
        memory_tracker->Keeper().NoteGpuWrite(device_addr, size);
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size, false);
    }
    // Also the source of buffer-to-image copies, whose offsets must be a multiple of the texel
    // block size (up to 16 bytes); the storage alignment can be as small as 4 (AMD).
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              std::max<u64>(instance.StorageMinAlignment(), 16));
    memory->CopySparseMemory(device_addr, staging.mapped, staging.size);
    staging.Flush();
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionGpuModified(addr, size);
}

void BufferCache::ProcessFaultBuffer() {
    fault_manager->ProcessFaultBuffer();
}

boost::container::small_vector<BufferCache::DmaBufferRead, 16> BufferCache::SynchronizeDmaBuffers(
    std::span<const DmaRange> ranges) {
    boost::container::small_vector<DmaBufferRead, 16> reads;
    EnsurePageTable();
    if (!UploadDiagnostics::dma_bounds.load(std::memory_order_relaxed))
        ranges = {};
    (ranges.empty() ? UploadDiagnostics::dma_full_calls : UploadDiagnostics::dma_bounded_calls)
        .fetch_add(1, std::memory_order_relaxed);
    u64 skipped{};
    for (const auto& range : resident_ranges) {
        const u64 begin = range.start << block_shift;
        const u64 end_address = range.end << block_shift;
        if (!ranges.empty() && std::ranges::none_of(ranges, [&](const auto& read) {
                return begin < read.second && read.first < end_address;
            })) {
            ++skipped;
            continue;
        }
        // Per arena page, and in pieces a u32 size can hold.
        const u64 max_blocks = u64{1} << (31 - block_shift);
        for (u64 block = range.start; block < range.end;) {
            const u64 page = block >> blocks_per_arena_page_shift;
            const u64 end = std::min<u64>({range.end, (page + 1) << blocks_per_arena_page_shift,
                                           block + max_blocks});
            const auto* arena = address_space[page];
            const VAddr address = block << block_shift;
            const u32 size = static_cast<u32>((end - block) << block_shift);
            SynchronizeMemory(arena, address, size, false, false);
            scheduler.StageAccess(address, size, false);
            reads.push_back({arena, arena->Offset(address), size});
            block = end;
        }
    }
    UploadDiagnostics::dma_ranges_skipped.fetch_add(skipped, std::memory_order_relaxed);
    // EnsureResident may have uploaded new page-table entries while other resources
    // were bound. Include that read only after the last possible upload.
    reads.push_back(
        {bda_pagetable_buffer.get(), 0, static_cast<u32>(bda_pagetable_buffer->SizeBytes())});
    reads.push_back(
        {bda_pagetable_root.get(), 0, static_cast<u32>(bda_pagetable_root->SizeBytes())});
    return reads;
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    const u64 page_size = u64{1} << arena_page_bits;

    const Buffer* arena = address_space[first_page];
    bool single = true;
    for (u64 page = first_page + 1; page <= last_page; ++page) {
        single &= address_space[page] == arena;
    }
    if (single && arena) {
        return arena;
    }

    // The new arena covers the arenas the access touches as a whole when that fits the buffer
    // size limit; otherwise only the pages of the access, and the rest of those arenas stays
    // with them. Either way the pages it covers are all reached through it from now on.
    VAddr begin = first_page << arena_page_bits;
    VAddr end = (last_page + 1) << arena_page_bits;
    ASSERT_MSG(end - begin <= max_arena_size,
               "Buffer request {:#x}-{:#x} exceeds the device's buffer size limit {:#x}",
               first_block << block_shift, (last_block + 1) << block_shift, max_arena_size);
    if (!single) {
        VAddr merged_begin = begin;
        VAddr merged_end = end;
        for (u64 page = first_page; page <= last_page; ++page) {
            if (const Buffer* old = address_space[page]) {
                merged_begin = std::min<VAddr>(merged_begin, old->cpu_addr);
                merged_end = std::max<VAddr>(merged_end, old->cpu_addr + old->size_bytes);
            }
        }
        if (merged_end - merged_begin <= max_arena_size) {
            begin = merged_begin;
            end = merged_end;
        }
        LOG_WARNING(Render, "Migrating arena {:#x}-{:#x}", begin, end);
        ++arena_migrations;
        // Accesses recorded through the superseded arenas are tracked under their handles and
        // would not be seen by hazard checks on the new one.
        runtime.FlushBarriers();
    }

    auto* new_arena = &arenas.emplace_back(instance, begin, end - begin, MemoryType::Sparse);
    if (!single) {
        const u64 base_block = begin >> block_shift;
        const u64 end_block = end >> block_shift;
        auto* bind = BindsForArena(new_arena);
        resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
            const u64 start = std::max(base_block, backing.start);
            const u64 stop = std::min(end_block, backing.end);
            bind->binds.push_back(vk::SparseMemoryBind{
                .resourceOffset = (start - base_block) << block_shift,
                .size = (stop - start) << block_shift,
                .memory = backing.memory,
                .memoryOffset = (backing.offset + start - backing.start) << block_shift,
            });
        });
    }
    for (VAddr page = begin; page < end; page += page_size) {
        address_space[page >> arena_page_bits] = new_arena;
    }
    return new_arena;
}

void BufferCache::EnsurePageTable() {
    if (bda_pagetable_buffer) {
        return;
    }
    const u64 num_blocks = u64{1} << (ADDRESS_SPACE_BITS - block_shift);
    const u64 table_size = num_blocks * sizeof(vk::DeviceAddress);
    bda_pagetable_buffer = std::make_unique<Buffer>(instance, 0, table_size,
                                                    MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, table_size, 0u);
    bda_pagetable_root = std::make_unique<Buffer>(instance, 0, sizeof(vk::DeviceAddress),
                                                  MemoryType::DeviceLocal, "BDA Page Table Root");
    const auto table_address = bda_pagetable_buffer->BufferDeviceAddress();
    runtime.InlineData(bda_pagetable_root.get(), 0, static_cast<u32>(table_address));
    runtime.InlineData(bda_pagetable_root.get(), 4, static_cast<u32>(table_address >> 32));
    VmaDiagnostics::Tag(instance.GetAllocator(), bda_pagetable_buffer->buffer.allocation,
                        "buffer/bda-page-table");
    VmaDiagnostics::Tag(instance.GetAllocator(), bda_pagetable_root->buffer.allocation,
                        "buffer/bda-page-table-root");

    // Entries for the blocks made resident before the table existed, through the arena that
    // now covers each one (as EnsureResident writes them), in pieces of at most 32768 blocks.
    constexpr u64 MaxBlocks = 32768;
    u64 written{};
    for (const auto& range : resident_ranges) {
        for (u64 first = range.start; first < range.end;) {
            const u64 last = std::min(range.end, first + MaxBlocks);
            const auto staging = staging_pool.Request((last - first) * sizeof(vk::DeviceAddress),
                                                      MemoryType::HostUncached);
            auto* addresses = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
            for (u64 block = first; block < last; ++block) {
                const Buffer* arena = address_space[block >> blocks_per_arena_page_shift];
                ASSERT_MSG(arena, "Resident block {:#x} without an arena", block);
                *(addresses++) =
                    range.address
                        ? range.address + ((range.offset + block - range.start) << block_shift)
                        : arena->BufferDeviceAddress() + (block << block_shift) - arena->cpu_addr;
            }
            staging.Flush();
            const std::array copy{vk::BufferCopy{staging.offset, first * sizeof(vk::DeviceAddress),
                                                 (last - first) * sizeof(vk::DeviceAddress)}};
            runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copy);
            written += last - first;
            first = last;
        }
    }
    LOG_INFO(Render_Vulkan, "BDA page table created: {} MiB, {} resident blocks entered",
             table_size >> 20, written);
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    if (bind_ranges.Empty()) {
        return;
    }

    const auto& allocation = resident_allocations.emplace_back(
        AllocateResidentMemory(u64{resident_blocks} << block_shift));
    const auto device_memory = *allocation.memory;

    // Page-table entries only when the table exists (EnsurePageTable writes the earlier ones).
    const bool page_table = bda_pagetable_buffer != nullptr;
    boost::container::small_vector<vk::BufferCopy, 8> copies;
    Vulkan::StagingBufferRef staging{};
    if (page_table) {
        staging = staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress),
                                       MemoryType::HostUncached);
    }

    u64 memory_offset{};
    ArenaBinds* binds = BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.address = allocation.address;
        backing.offset = memory_offset >> block_shift; // blocks, as SubRange/CanMergeWith use
        resident_ranges.Add(backing);

        LOG_DEBUG(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const auto& bind = binds->binds.emplace_back(vk::SparseMemoryBind{
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = device_memory,
            .memoryOffset = memory_offset,
        });
        memory_offset += bind.size;

        if (!page_table) {
            continue;
        }
        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = allocation.address
                                 ? allocation.address + bind.memoryOffset + block
                                 : arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    if (page_table) {
        staging.Flush();
        runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
    }
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    // Publish each upload before reserving the next block. Large bindings must use the
    // bounded staging ring too: a dedicated allocation per dirty binding can otherwise
    // retain many hundreds of MiB until a submission completes. Include snapshot page
    // padding in the limit, including its retry after a concurrent CPU write.
    constexpr u64 UploadBlockSize = 16_MB;
    const VAddr end = device_addr + size;
    for (VAddr address = device_addr; address < end;) {
        const u32 bytes = static_cast<u32>(std::min(
            end - address, UploadBlockSize - (address & (TRACKER_BYTES_PER_PAGE - 1))));
        UploadMemory(arena, address, bytes, is_written);
        address += bytes;
    }
    // Image aliases are matched against the complete binding, not individual upload chunks.
    if (is_texel_buffer && !is_written) {
        Common::Profiler::FineScope scope{"Buffer.TexelImageSync"};
        return SynchronizeMemoryFromImage(arena, device_addr, size);
    }
    if (!is_written) {
        return SynchronizeMemoryFromGpuImage(arena, device_addr, size);
    }
    return false;
}

void BufferCache::UploadMemory(const Buffer* arena, VAddr device_addr, u32 size, bool is_written) {
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    Vulkan::StagingBufferRef staging{};
    // Pages holding kept GPU bytes upload in pieces (see GpuByteKeeper).
    constexpr u32 KeeperExtraRanges = 4 * GpuByteKeeper::MaxRunsPerPage;
    u32 keeper_budget = KeeperExtraRanges;
    auto& keeper = memory_tracker->Keeper();
    // CPU-modified pages upload guest memory: a deferred image write-back of them lands first
    // (outside the tracking locks the snapshot holds).
    if (texture_cache.HasPendingWritebacks() &&
        memory_tracker->IsRegionCpuModified(device_addr, size)) {
        texture_cache.WaitPendingWritebacks(device_addr, size,
                                            UploadDiagnostics::WritebackReader::BufferUpload);
    }
    const auto uploaded_bytes = [&] {
        return memory_tracker->SnapshotForUpload(
            device_addr, size, is_written,
            [&](u64 capacity) {
                // All tracking locks are released here, including on a capacity retry. Reserve
                // the copy metadata too: the snapshot callback must not allocate.
                Common::Profiler::Scope scope{"Buffer.StagingRequest"};
                copies.reserve(capacity / TRACKER_BYTES_PER_PAGE + KeeperExtraRanges);
                staging = staging_pool.Request(capacity, MemoryType::HostUncached);
            },
            [&](u64 run_addr, u64 run_size) {
                keeper.ForEachUpload(run_addr, run_size, keeper_budget, [&](u64 addr, u64 bytes) {
                    memory->CopySparseMemory(addr, staging.mapped + total_size_bytes, bytes);
                    copies.emplace_back(staging.offset + total_size_bytes,
                                        addr - arena->cpu_addr, bytes);
                    total_size_bytes += bytes;
                });
            },
            [&](VAddr address, size_t count, u64* hashes) {
                memory->HashSparsePages(address, count * TRACKER_BYTES_PER_PAGE,
                                        TRACKER_BYTES_PER_PAGE, hashes);
            });
    }();

    if (PageHeat::enabled.load(std::memory_order_relaxed) && !copies.empty()) [[unlikely]] {
        PageHeat::NoteUploads({copies.data(), copies.size()}, arena->cpu_addr,
                              liverpool->diagnostic_guest_flip);
    }
    // Vulkan publication/retirement never runs under a tracking lock.
    if (uploaded_bytes != 0 && !copies.empty()) {
        Common::Profiler::Counter("Buffer.UploadBytes", static_cast<int64_t>(total_size_bytes));
        Common::Profiler::Scope upload_scope{"Buffer.Upload"};
        ++arena_uploads.calls;
        arena_uploads.bytes += total_size_bytes;
        arena_uploads.regions += copies.size();
        arena_uploads.written += is_written;
        ++arena_uploads.binding_sizes[size <= 16_KB    ? 0
                                      : size <= 64_KB  ? 1
                                      : size <= 256_KB ? 2
                                                       : 3];
        staging.buffer->Flush(staging.offset, total_size_bytes);
        runtime.CopyBuffer(staging.buffer, arena, copies);
    }
}

bool BufferCache::SynchronizeMemoryFromGpuImage(const Buffer* arena, VAddr device_addr, u32 size) {
    // A render target or storage image lives only in its Vulkan image; the arena still holds
    // what was there before it was drawn. Reading it as memory needs the image tiled back into
    // guest layout, once per content version: later reads of the same contents find the arena
    // current.
    if (UploadDiagnostics::raw_sync_off.load(std::memory_order_relaxed)) {
        return false;
    }
    const ImageId image_id = texture_cache.FindGpuWrittenImage(device_addr, size);
    if (!image_id) {
        return false;
    }
    Image& image = texture_cache.GetImage(image_id);
    const u64 version = image.write_epoch;
    if (image.buffer_synced_version == version) {
        return false;
    }
    if (!TileImageIntoArena(arena, device_addr, size, image)) {
        return false;
    }
    image.buffer_synced_version = version;
    UploadDiagnostics::raw_syncs.fetch_add(1, std::memory_order_relaxed);
    UploadDiagnostics::raw_sync_bytes.fetch_add(image.info.guest_size, std::memory_order_relaxed);
    if (raw_image_sync_logs < 32) {
        ++raw_image_sync_logs;
        LOG_INFO(Render_Vulkan,
                 "Raw buffer read of GPU-written image {:#x} {}x{} {} (read {:#x} bytes, image {:#x}): "
                 "tiled back into the buffer cache",
                 image.info.guest_address, image.info.size.width, image.info.size.height,
                 vk::to_string(image.info.pixel_format), size, image.info.guest_size);
    }
    return true;
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    if (auto type = texture_cache.IsMeta(device_addr)) {
        if (*type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            return true;
        } else if (texture_cache.IsSingleSampleCMask(device_addr)) {
            // GCN NOAA CMASK uses one 0xf nibble per expanded color tile.
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, 0xffffffffu);
            static u32 diagnostic_count{};
            if (diagnostic_count++ < 8) {
                LOG_INFO(Render_Vulkan, "Expanded single-sample CMASK read {:#x} size={:#x}",
                         device_addr, size);
            }
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}", magic_enum::enum_name(*type));
        }
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        return false;
    }
    // Same content versioning as SynchronizeMemoryFromGpuImage: a formatted read of contents
    // already tiled back finds the arena current instead of tiling the whole image again
    // (MHR's title screen issued ~765 such reads per frame, ~9.5 GB of tiling).
    Image& image = texture_cache.GetImage(image_id);
    const u64 version = image.write_epoch;
    if (image.buffer_synced_version == version) {
        UploadDiagnostics::texel_sync_skips.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!TileImageIntoArena(arena, device_addr, size, image)) {
        return false;
    }
    image.buffer_synced_version = version;
    return true;
}

bool BufferCache::TileImageIntoArena(const Buffer* arena, VAddr device_addr, u32 size,
                                     Image& image) {
    ASSERT_MSG(device_addr == image.info.guest_address,
               "Texel buffer aliases image subresources {:x} : {:x}", device_addr,
               image.info.guest_address);
    // Bounded: which GPU image is being read through a formatted buffer view and how large the
    // guest-layout tiling it forces is. gpu_memory request re-arms the budget.
    if (scheduler.TakePassBreakLog()) {
        LOG_INFO(Render_Vulkan,
                 "Internal scale: texel buffer sync from image {}x{} {} L:{} M:{} {:#x} request={} "
                 "guest_size={} scaled={} tiled={}",
                 image.info.size.width, image.info.size.height,
                 vk::to_string(image.info.pixel_format), image.info.resources.layers,
                 image.info.resources.levels, image.info.guest_address, size,
                 image.info.guest_size, image.IsScaled(), bool(image.info.props.is_tiled));
    }
    texture_cache.RecordImageBufferSync(image.info.guest_size);
    const u64 arena_offset = arena->Offset(device_addr);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    u32 copy_size = 0;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
        copy_size += mip_info.size;
    }
    if (buffer_copies.empty()) {
        return false;
    }
    // The tiling writes the arena outside the barrier tracker; order it against earlier accesses
    // and register the write for later ones.
    if (runtime.IsBufferAccessed(arena, arena_offset, copy_size, true)) {
        runtime.FlushBarriers();
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena->Handle(), arena_offset, copy_size);
    runtime.AccessBuffer(arena, arena_offset, copy_size, vk::PipelineStageFlagBits2::eAllCommands,
                         vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite);
    return true;
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    vk::Result submit_result;
    {
        // The submission worker uses the same queue from its own thread. Binds only add
        // residency, so queueing them ahead of command buffers still in the worker FIFO is safe.
        Common::Profiler::Scope scope{"Buffer.BindSparse"};
        std::scoped_lock lock{instance.QueueMutex()};
        submit_result = instance.GetGraphicsQueue().bindSparse(sparse_info);
    }
    if (submit_result != vk::Result::eSuccess) {
        // Device lost after a GPU fault: fail the submission (and the session) instead of
        // aborting, also during renderer teardown.
        throw std::runtime_error(
            fmt::format("vkQueueBindSparse failed: {}", vk::to_string(submit_result)));
    }
    memory_semaphore.Submitted(signal_tick);

    pending_binds.clear();
}

} // namespace VideoCore
