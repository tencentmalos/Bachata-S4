// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// SessionCore owns lifecycle/generation; this backend owns the FEX context and
// production GuestRuntime (Module/Linker/VM/thread/TLS/HLE). An empty executable
// remains the explicitly selected CPU smoke path, never a fallback for game failure.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fmt/format.h>
#include "common/elf_info.h"
#include "common/scm_rev.h"
#if defined(__ANDROID__)
#include <android/log.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/system_properties.h>
#endif
#include <unistd.h>

#include "core/guest_cpu/api/address_space.h"
#include "core/guest_cpu/api/context.h"
#include "core/guest_cpu/api/execution.h"
#include "core/guest_cpu/api/memory.h"
#include "core/guest_cpu/api/registers.h"
#include "core/guest_cpu/api/result.h"
#include "core/guest_cpu/api/status.h"
#include "core/host_runtime/session_backend_fex.h"
#if defined(SHADPS4_TYPED_HLE_HOST)
#include "core/host_runtime/orbis_pad_adapter.h"
#endif
#include "core/diagnostics/diagnostics_hub.h"
#include "core/diagnostics/diagnostics_hub_registry.h"
#include "core/diagnostics/pipeline_handoff.h"
#include "core/diagnostics/trace_identity.h"
#if defined(SHADPS4_TYPED_HLE_HOST)
#include "core/guest_cpu/fex/fex_context.h"
#include "core/host_runtime/guest_runtime.h"
#include "core/host_runtime/guest_reservation.h"
#include "common/path_util.h"
#include "common/profiler.h"
#include "common/logging/log.h"
#endif

namespace Core::HostRuntime {

using namespace Core::GuestCpu;

namespace {

void RuntimeStage(const char* stage) {
#if defined(SHADPS4_TYPED_HLE_HOST)
    Common::Profiler::Bookmark(stage);
#endif
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_INFO, "ProductionRuntime", "%s", stage);
#endif
}

std::atomic<std::uint64_t> next_stop_ticket{1};
constexpr std::uint64_t kReservationSize = std::uint64_t{1} << 28;
constexpr std::uint64_t kMappingSize = 0x4000;
constexpr std::uint64_t kCodeOffset = 0x10000;
constexpr std::uint64_t kStackOffset = 0x20000;

#if defined(__ANDROID__) && defined(SHADPS4_TYPED_HLE_HOST)
// Under RenderDoc, Turnip allocates every capture/replay-able buffer as a KGSL SVM
// buffer (CPU address == GPU address). KGSL picks that address top-down below its
// 64-bit GPU VA size (256 GiB on Adreno 740), which the guest envelope otherwise
// covers completely: the first such allocation then fails with out of device memory.
// Returns the top of that window, or 0 when no capture layer is requested or KGSL
// does not report it.
std::uint64_t KgslSvmTopForCapture() {
    char layer[PROP_VALUE_MAX]{};
    if (__system_property_get("debug.shadps4.renderdoc_layer", layer) <= 0 || layer[0] != '1')
        return 0;
    struct KgslGetProperty {
        unsigned int type;
        void* value;
        std::size_t size;
    };
    constexpr unsigned int KgslPropGpuVa64Size = 0x2C;
    std::uint64_t va64 = 0;
    KgslGetProperty request{KgslPropGpuVa64Size, &va64, sizeof(va64)};
    const int fd = ::open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return 0;
    const int result = ::ioctl(fd, _IOWR(0x09, 0x2, KgslGetProperty), &request);
    ::close(fd);
    return result == 0 ? va64 : 0;
}
constexpr std::uint64_t kKgslCaptureWindow = std::uint64_t{32} << 30;
#endif

// Bounded decrement loop; rdi = iteration count. Ends by jumping to the backend
// return gate (StopReason::Returned). Large-but-finite so a Cancel can interrupt
// it while a natural return is still reachable.
std::vector<std::uint8_t> BuildLoopRoutine(std::uint64_t gate_address) {
    std::vector<std::uint8_t> code;
    auto emit = [&](std::initializer_list<std::uint8_t> bytes) {
        for (auto b : bytes)
            code.push_back(b);
    };
    emit({0x48, 0x83, 0xef, 0x01}); // sub rdi, 1
    emit({0x75, 0xfa});             // jne -6
    emit({0x49, 0xbf});             // movabs r15, imm64
    for (int i = 0; i < 8; ++i)
        code.push_back(static_cast<std::uint8_t>((gate_address >> (8 * i)) & 0xff));
    emit({0x41, 0xff, 0xe7}); // jmp r15
    return code;
}

// The FEX-backed per-session runtime: the guest_cpu resources SessionCore holds
// as an opaque shared_ptr<SessionRuntime>.
struct FexSessionRuntime final : SessionRuntime {
    std::unique_ptr<GuestAddressSpace> space;
    std::unique_ptr<CpuContext> context;
    ThreadHandle thread{};
#if defined(SHADPS4_TYPED_HLE_HOST)
    std::unique_ptr<GuestRuntime> production;
    std::vector<std::string> args;
#endif

    // RequestCancel stores the ticket keyed by a monotonic StopTicket value, so
    // concurrent stoppers do not clobber each other's ticket. WaitStopped looks
    // it up. Guarded by its own mutex; independent of SessionCore's lock.
    std::mutex ticket_mtx;
    std::unordered_set<std::uint64_t> production_tickets;
    std::unordered_map<std::uint64_t, InterruptTicket> tickets;

    // Session pause (app in the background); serializes pause and release requests.
    std::mutex pause_mtx;
    bool paused{};

    // DiagnosticsHub publisher for this generation (spec §3.1). Registered at
    // Prepare, revoked at Destroy. Producers push stage/present advances into it;
    // a null publisher (registration failed) makes every push a no-op.
    std::uint64_t generation{0};
    std::shared_ptr<Diagnostics::DiagnosticsPublisher> diag;
};

} // namespace

Result<std::shared_ptr<SessionRuntime>> FexSessionBackend::Prepare(
    const SessionParams& params) try {
#if defined(SHADPS4_TYPED_HLE_HOST)
    Common::Profiler::Bookmark(("Session.Generation." + std::to_string(params.generation)).c_str());
    Common::Profiler::Phase prepare_phase{"Startup.Prepare"};
#endif
    auto rt = std::make_shared<FexSessionRuntime>();

    AddressSpaceConfig cfg{};
    cfg.reservation_size = kReservationSize;
    cfg.max_address = QueryBackendCapabilities().max_guest_address;
#if defined(__ANDROID__)
    // A/B switches for the lock-free HLE paths, read once per Session generation.
    const auto property_off = [](const char* name) {
        char value[PROP_VALUE_MAX]{};
        return __system_property_get(name, value) > 0 && value[0] == '0' && value[1] == 0;
    };
    cfg.fast_data_pins = !property_off("debug.shadps4.fast_data_pins");
    [[maybe_unused]] const bool fast_hle_resume = !property_off("debug.shadps4.fast_hle_resume");
#else
    [[maybe_unused]] const bool fast_hle_resume = true;
#endif
#if defined(SHADPS4_TYPED_HLE_HOST)
    if (!params.executable_path.empty()) {
        cfg.preferred_base = GuestRuntime::ReservationBegin;
        cfg.reservation_size = GuestRuntime::ReservationEnd - GuestRuntime::ReservationBegin;
        cfg.owned_ranges = {
            {GuestAddress{GuestRuntime::ReservationBegin},
             0x10000000 - GuestRuntime::ReservationBegin},
            {GuestAddress{0x100000000ULL}, GuestRuntime::ReservationEnd - 0x100000000ULL}};
#if defined(__ANDROID__)
        std::ifstream maps("/proc/self/maps");
        auto available = ExcludeHostMappings(cfg.owned_ranges, maps);
        if (!available)
            return available.GetError();
        cfg.owned_ranges = std::move(available).Value();
        if (const auto svm_top = KgslSvmTopForCapture();
            svm_top > kKgslCaptureWindow && svm_top <= GuestRuntime::ReservationEnd) {
            // Leave the upper two windows available for fixed guest mappings.
            // God of War uses both 0x37d9000000 and 0x3e40800000 on a device
            // with a 256 GiB SVM ceiling. KGSL also accepts lower free SVM ranges.
            const auto window_end =
                svm_top > 3 * kKgslCaptureWindow ? svm_top - 2 * kKgslCaptureWindow : svm_top;
            const auto window_begin = window_end - kKgslCaptureWindow;
            ExcludeRange(cfg.owned_ranges, window_begin, window_end);
            LOG_INFO(Core, "RenderDoc capture: guest VA {:#x}-{:#x} left to KGSL SVM buffers",
                     window_begin, window_end);
        }
#endif
    }
#else
    if (!params.executable_path.empty())
        return MakeError(ErrorCategory::Unsupported, "Prepare",
                         "production host library is required");
#endif
    RuntimeStage("prepare: reserve guest VA");
    auto space_r = GuestAddressSpace::Create(cfg);
    if (!space_r)
        return space_r.GetError();
    rt->space = std::move(space_r).Value();
#if defined(SHADPS4_TYPED_HLE_HOST)
    if (!params.executable_path.empty()) {
        RuntimeStage("prepare: create FEX context");
        CpuConfig cpu_config;
        cpu_config.resume_internal_drains = true;
        cpu_config.fast_hle_resume = fast_hle_resume;
        LOG_INFO(Core, "HLE fast paths: data pins {}, continuation {}",
                 cfg.fast_data_pins ? "on" : "off", fast_hle_resume ? "on" : "off");
#if defined(__ANDROID__)
        // Shell-set debug property, read once for this Session generation.
        // No listener on ordinary startup and no public-network binding.
        char debug_port[PROP_VALUE_MAX]{};
        if (__system_property_get("debug.shadps4.guest_debug_port", debug_port) > 0) {
            char* end{};
            const auto port = std::strtoul(debug_port, &end, 10);
            if (end != debug_port && !*end && port >= 1024 && port <= 65535)
                cpu_config.guest_debug_port = static_cast<std::uint16_t>(port);
        }
        char debug_wait[PROP_VALUE_MAX]{};
        __system_property_get("debug.shadps4.guest_debug_wait", debug_wait);
        cpu_config.guest_debug_wait = debug_wait[0] == '1' && debug_wait[1] == 0;
#endif
        auto context = CreateContext(cpu_config, *rt->space);
        if (!context)
            return context.GetError();
        rt->context = std::move(context).Value();
        // Android discards stderr. Keep fatal-only FEX evidence with process /
        // generation identity; ordinary execution emits nothing here.
        const auto fatal_log = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
            ("fex-fault-" + std::to_string(::getpid()) + "-" +
             std::to_string(params.generation) + ".txt");
        if (!Fex::SetFexFatalLog(*rt->context, fatal_log.c_str()))
            RuntimeStage("warning: FEX fatal diagnostic file unavailable");
        auto* registry =
            static_cast<Hle::HleCallRegistry*>(Fex::FexHleRegistryPointer(*rt->context));
        RuntimeStage("prepare: create production VM/Linker");
        rt->production = std::make_unique<GuestRuntime>(*rt->context, *rt->space, *registry);
        if (params.create_save_dialog)
            rt->production->ConfigureSaveDialog(params.create_save_dialog(params.generation));
        if (params.create_window) {
            if (!params.load_graphics_driver)
                throw std::runtime_error("Rendered session requires a native driver provider");
            rt->production->ConfigureGraphics(params.create_window(params.generation),
                                              params.load_graphics_driver());
        }
        std::vector<std::filesystem::path> modules;
        for (const auto& path : params.module_paths)
            modules.emplace_back(path);
        std::string executable = params.executable_path;
#if defined(__ANDROID__)
        // GPU replay (GuestGpuReplay): while this shell-set property names a trace (a path, or a
        // name in CapturesDir/gpu_replay), every session replays it instead of the chosen game.
        char replay[PROP_VALUE_MAX]{};
        if (__system_property_get("debug.shadps4.gpu_replay", replay) > 0) {
            std::filesystem::path trace{replay};
            if (!trace.has_parent_path()) {
                trace = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                        "gpu_replay" / trace;
                if (!trace.has_extension())
                    trace += ".sgpurply";
            }
            executable = trace.string();
            modules.clear();
            RuntimeStage(("prepare: GPU replay of " + executable).c_str());
        }
#endif
        RuntimeStage("prepare: load/relocate modules");
        rt->production->Prepare(executable, modules);
        RuntimeStage("prepare: ready");
        if (const auto& info = Common::ElfInfo::Instance(); info.IsInitialized()) {
            Common::Profiler::BeginSession(fmt::format(
                "title={} app_ver={} build={} generation={} frame=videoout_present_success",
                info.GameSerial(), info.AppVer(), Common::g_scm_rev, params.generation));
        }
        rt->args = {executable};
        rt->generation = params.generation;
        rt->diag = Diagnostics::DiagnosticsHub::Instance().Acquire(params.generation);
        return std::shared_ptr<SessionRuntime>(std::move(rt));
    }
#endif

    const std::uint64_t base = rt->space->ReservationBase().value;
    const std::uint64_t code_base = base + kCodeOffset;
    const std::uint64_t stack_top = base + kStackOffset + kMappingSize - 16;

    if (auto m = rt->space->Map(GuestRange{GuestAddress{code_base}, kMappingSize},
                                GuestPermission::Read | GuestPermission::Write);
        !m)
        return m.GetError();
    if (auto m =
            rt->space->Map(GuestRange{GuestAddress{stack_top - kMappingSize + 16}, kMappingSize},
                           GuestPermission::Read | GuestPermission::Write);
        !m)
        return m.GetError();

    auto ctx_r = CreateContext(CpuConfig{}, *rt->space);
    if (!ctx_r)
        return ctx_r.GetError();
    rt->context = std::move(ctx_r).Value();

    const std::uint64_t gate = rt->context->Capabilities().return_gate_address;
    if (gate == 0)
        return MakeError(ErrorCategory::BackendFailure, "FexSessionBackend::Prepare",
                         "backend reported no return gate");

    auto code = BuildLoopRoutine(gate);
    if (auto w = rt->space->Write(GuestAddress{code_base},
                                  {reinterpret_cast<const std::byte*>(code.data()), code.size()});
        !w)
        return w.GetError();
    if (auto p = rt->space->Protect(GuestRange{GuestAddress{code_base}, kMappingSize},
                                    GuestPermission::Read | GuestPermission::Execute);
        !p)
        return p.GetError();

    const std::uint64_t iters =
        params.iterations != 0 ? params.iterations : (std::uint64_t{1} << 32);
    ThreadInit init{};
    init.entry_rip = GuestCodeAddress{code_base};
    init.initial_rsp = GuestAddress{stack_top};
    init.guest_tid = 1;
    init.initial_state.fields = RegisterValidity::Gpr;
    init.initial_state.gpr_mask = (1u << Index(Gpr::Rdi));
    init.initial_state.values.Set(Gpr::Rdi, iters);

    auto th_r = rt->context->CreateThread(init);
    if (!th_r)
        return th_r.GetError();
    rt->thread = th_r.Value();

    rt->generation = params.generation;
    rt->diag = Diagnostics::DiagnosticsHub::Instance().Acquire(params.generation);

    return std::shared_ptr<SessionRuntime>(std::move(rt));
} catch (const std::bad_alloc&) {
    RuntimeStage("prepare: failed: production runtime allocation failed");
    return MakeError(ErrorCategory::OutOfMemory, "FexSessionBackend::Prepare",
                     "production runtime allocation failed");
} catch (const std::exception& error) {
    RuntimeStage((std::string{"prepare: failed: "} + std::string{error.what()}.substr(0, 1024)).c_str());
    return MakeError(ErrorCategory::BackendFailure, "FexSessionBackend::Prepare", error.what());
}

RunReport FexSessionBackend::Run(SessionRuntime& runtime) {
    auto& rt = static_cast<FexSessionRuntime&>(runtime);
    RunReport report;
#if defined(SHADPS4_TYPED_HLE_HOST)
    if (rt.production) {
        RuntimeStage("run: enter production guest");
        auto run = rt.production->Run(rt.args);
        RuntimeStage("run: guest returned to host");
        if (!run) {
            report.outcome = RunOutcome::BackendFailed;
            report.error_category = static_cast<std::uint32_t>(run.GetError().category);
            report.detail = Describe(run.GetError());
        } else {
            report.outcome = run.Value().reason == StopReason::Returned    ? RunOutcome::Returned
                             : run.Value().reason == StopReason::Cancelled ? RunOutcome::Cancelled
                             : run.Value().reason == StopReason::GuestFault
                                 ? RunOutcome::Faulted
                                 : RunOutcome::BackendFailed;
            report.detail = "guest return=" + std::to_string(run.Value().return_value) +
                            " reason=" + std::string(ToString(run.Value().reason));
            if (const auto& fault = run.Value().fault) {
                if (fault->guest_rip)
                    report.detail += " guest_rip=" + std::to_string(*fault->guest_rip);
                if (fault->syscall_operation) {
                    report.detail += " operation=" + std::to_string(*fault->syscall_operation);
                    report.detail +=
                        " import=" + rt.production->OperationName(*fault->syscall_operation);
                }
                report.detail +=
                    " context=" + std::to_string(fault->context_id) +
                    " thread=" + std::to_string(run.Value().snapshot.thread_id) +
                    " generation=" + std::to_string(fault->thread_generation) +
                    " invocation=" + std::to_string(fault->invocation_id) +
                    " category=" + std::to_string(static_cast<unsigned>(fault->syscall_category));
                report.error_category = static_cast<std::uint32_t>(fault->syscall_category);
            }
        }
        // The Service releases the runtime immediately after a terminal result.
        // Keep the bounded reason in logcat before teardown removes the RSP
        // endpoint; a disconnected debugger must not guess why the guest ended.
        RuntimeStage((std::string{"run: terminal outcome="} + ToString(report.outcome) +
                      (run ? " reason=" + std::string{ToString(run.Value().reason)} : "") +
                      " detail=" + report.detail.substr(0, 1024)).c_str());
        report.detail += "\n" + rt.production->Diagnostics();
        return report;
    }
#endif
    auto run = rt.context->Run(rt.thread, RunOptions{});
    if (!run) {
        report.outcome = RunOutcome::BackendFailed;
        report.error_category = static_cast<std::uint32_t>(run.GetError().category);
        report.detail = Describe(run.GetError());
        return report;
    }
    const RunResult& r = run.Value();
    switch (r.primary_reason) {
    case StopReason::Returned:
        report.outcome = RunOutcome::Returned;
        break;
    case StopReason::Cancelled:
        report.outcome = RunOutcome::Cancelled;
        break;
    case StopReason::GuestFault: {
        report.outcome = RunOutcome::Faulted;
        std::string detail = "guest fault";
        if (r.fault && r.fault->guest_rip)
            detail += " guest_rip=0x" + [](std::uint64_t v) {
                static const char* h = "0123456789abcdef";
                std::string s;
                for (int i = 60; i >= 0; i -= 4)
                    s += h[(v >> i) & 0xf];
                return s;
            }(*r.fault->guest_rip);
        report.detail = std::move(detail);
        break;
    }
    case StopReason::BackendFailure:
        report.outcome = RunOutcome::BackendFailed;
        report.detail = "backend failure";
        break;
    case StopReason::Unsupported:
        report.outcome = RunOutcome::Unsupported;
        report.detail = "unsupported";
        break;
    case StopReason::PauseRequested:
    case StopReason::StepComplete:
    case StopReason::HleBoundary:
    default:
        report.outcome = RunOutcome::Unexpected;
        report.detail = "unexpected stop reason for smoke session";
        break;
    }
    return report;
}

Status FexSessionBackend::SetPaused(SessionRuntime& runtime, bool paused) {
    auto& rt = static_cast<FexSessionRuntime&>(runtime);
#if defined(SHADPS4_TYPED_HLE_HOST)
    if (rt.production) {
        // A pause still taking effect when released: owners reach a safe point within a few
        // milliseconds, so this only bounds a stuck owner.
        constexpr std::uint64_t ReleaseBudgetNs = 2'000'000'000;
        std::lock_guard lock{rt.pause_mtx};
        if (paused == rt.paused)
            return Ok();
        if (paused) {
            // Devices first, so nothing the guest queues meanwhile reaches them; the guest is
            // told it runs in the background before it stops.
            rt.production->SetServicesPaused(true);
            auto held = rt.context->SetSessionPaused(true, 0);
            if (!held) {
                rt.production->SetServicesPaused(false);
                return held;
            }
        } else {
            auto released = rt.context->SetSessionPaused(false, ReleaseBudgetNs,
                [&] { rt.production->ResumeProcessClock(); });
            if (!released)
                return released; // still held, devices stay paused
            rt.production->SetServicesPaused(false);
        }
        rt.paused = paused;
        return Ok();
    }
#endif
    (void)rt;
    return MakeError(ErrorCategory::Unsupported, "SetPaused", "smoke session");
}

Result<StopTicket> FexSessionBackend::RequestCancel(SessionRuntime& runtime) {
    auto& rt = static_cast<FexSessionRuntime&>(runtime);
#if defined(SHADPS4_TYPED_HLE_HOST)
    if (rt.production) {
        auto result = rt.production->RequestCancel();
        if (!result)
            return result.GetError();
        std::lock_guard lock{rt.ticket_mtx};
        const auto id = next_stop_ticket.fetch_add(1);
        rt.production_tickets.insert(id);
        return StopTicket{id, true};
    }
#endif
    auto ticket = rt.context->RequestInterrupt(rt.thread, InterruptReason::Cancel);
    if (!ticket)
        return ticket.GetError();
    std::lock_guard lock{rt.ticket_mtx};
    const std::uint64_t id = next_stop_ticket.fetch_add(1);
    rt.tickets.emplace(id, ticket.Value());
    return StopTicket{id, true};
}

Status FexSessionBackend::WaitStopped(SessionRuntime& runtime, const StopTicket& ticket,
                                      std::uint64_t timeout_ns) {
    auto& rt = static_cast<FexSessionRuntime&>(runtime);
#if defined(SHADPS4_TYPED_HLE_HOST)
    if (rt.production) {
        {
            std::lock_guard lock{rt.ticket_mtx};
            if (!ticket.valid || !rt.production_tickets.contains(ticket.value))
                return MakeError(ErrorCategory::InvalidArgument, "WaitStopped",
                                 "unknown generation stop ticket");
        }
        return rt.production->WaitStopped(timeout_ns);
    }
#endif
    InterruptTicket it{};
    {
        std::lock_guard lock{rt.ticket_mtx};
        auto found = rt.tickets.find(ticket.value);
        if (found == rt.tickets.end())
            return MakeError(ErrorCategory::InvalidArgument, "FexSessionBackend::WaitStopped",
                             "unknown stop ticket");
        it = found->second;
    }
    auto receipt = rt.context->WaitStopped(it, timeout_ns);
    if (!receipt)
        return receipt.GetError();
    return Ok();
}

void FexSessionBackend::PublishLifecycle(std::uint64_t generation, std::uint32_t phase,
                                        std::string_view stage, std::string_view reason,
                                        std::string_view detail) noexcept {
    try {
#if defined(SHADPS4_TYPED_HLE_HOST)
        GlobalPadAdapter().DebugLifecycle(::getpid(), generation,
            Diagnostics::ProcessRunUuid(), phase);
#endif
        auto& hub = Diagnostics::DiagnosticsHub::Instance();
        auto publisher = hub.Acquire(generation);
        if (!publisher && phase == 1) {
            publisher = hub.Register(generation, static_cast<u64>(::getpid()));
            for (u32 i = 0; i < Diagnostics::kAdvanceSignalCount; ++i)
                publisher->MarkAvailable(static_cast<Diagnostics::AdvanceSignal>(i), false);
        }
        if (!publisher) return;
        publisher->SetPhase(phase);
        publisher->SetStage(stage);
        if (!reason.empty()) publisher->SetStopReason(reason);
        if (!detail.empty()) publisher->SetTerminalDetail(detail);
        if (phase == 5 || phase == 6) {
#if defined(SHADPS4_TYPED_HLE_HOST)
            // Preserve terminal evidence even if the renderer cannot display its last tooltip.
            std::string message(detail.substr(0, 512));
            for (auto& c : message) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
            const auto event = fmt::format(
                "[OVERLAY_EVENT] tag=session.terminal pid={} generation={} run_uuid={} mono_ns={} phase={} reason={} detail={}",
                ::getpid(), generation, Diagnostics::ProcessRunUuid(), Diagnostics::DiagnosticNowNs(),
                phase, reason, message);
            Common::Log::WriteOverlayEvent(event);
#endif
            Core::Diagnostics::Handoff::EndGeneration(generation);
            publisher->Complete();
        }
    } catch (...) {
        // Telemetry failure must not change execution or cancellation.
    }
}

void FexSessionBackend::Destroy(SessionRuntime& runtime) {
    auto& rt = static_cast<FexSessionRuntime&>(runtime);
    // Retain the independent snapshot while renderer/worker teardown is pending.
    rt.diag.reset();
#if defined(SHADPS4_TYPED_HLE_HOST)
    rt.production.reset();
#endif
    if (rt.context && rt.thread.IsValid())
        (void)rt.context->DestroyThread(rt.thread);
    rt.context.reset();
    rt.space.reset();
    rt.thread = ThreadHandle{};
    std::lock_guard lock{rt.ticket_mtx};
    rt.tickets.clear();
    rt.production_tickets.clear();
}

} // namespace Core::HostRuntime
