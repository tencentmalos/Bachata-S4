#include "video_core/renderer_vulkan/host_passes/spatial_upscale.h"
#include "core/emulator_settings.h"
#include <cmath>
#include <cstdlib>
#include "core/host_runtime/ds4_placement.h"
#include "core/host_runtime/guest_vr_sensor.h"
#include "core/host_runtime/vr_geometry.h"
#include "shader_recompiler/srt_gate_diag.h"
#include "shader_recompiler/ir/passes/srt_portable.h"
#include "core/diagnostics/overlay_control.h"
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/diagnostics/diagnostics_commands.h"
#if defined(__ANDROID__)
#include "core/libraries/audio/audioout_backend.h"
#include "video_core/renderer_vulkan/openxr/runtime.h"
#include "video_core/renderer_vulkan/openxr/status_scene.h"
#include "video_core/renderer_vulkan/openxr/cinema_environment.h"
#endif
#include "common/path_util.h"
#include "common/performance_hint.h"
#include "common/profiler.h"
#include "common/thread.h"
#include "common/gpu_timing.h"
#include "common/logging/log_stats.h"
#if !defined(SHADPS4_TYPED_HLE_HOST)
#include "core/guest_patch_desktop.h"
#endif
#if defined(SHADPS4_TYPED_HLE_HOST)
#include "core/host_runtime/guest_patch.h"
#include "core/host_runtime/orbis_pad_adapter.h"
#include "core/host_runtime/guest_auto_tag.h"
#include "core/host_runtime/guest_sync_metrics.h"
#include "core/host_runtime/guest_watchdog.h"
#include "core/host_runtime/guest_runtime.h"
#include "core/host_runtime/guest_wake_proxy.h"
#include "core/host_runtime/guest_cpu_placement.h"
#include "core/host_runtime/guest_audio.h"
#include "core/diagnostics/executable_export.h"
#endif

#include <charconv>
#include <chrono>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "spatial/debugbus/DebugCommandRegistry.h"
#include "core/libraries/gnmdriver/gnmdriver.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/replay/gpu_replay_recorder.h"
#if !defined(__ANDROID__)
#include "common/singleton.h"
#include "core/libraries/audio/audioout.h"
#include "input/controller.h"
#endif
#include "core/libraries/audio/surround_virtualizer.h"
#include "core/libraries/audio3d/audio3d.h"

#include "core/diagnostics/diagnostics_hub.h"
#include "core/libraries/pad/pad_vibration.h"
#include "core/diagnostics/pipeline_handoff.h"
#include "core/diagnostics/diagnostics_hub_registry.h"
#include "video_core/renderdoc.h"
#include "video_core/gpu_reshape_status.h"
#include "core/memory.h"
#include "core/guest_write_watch.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/upload_diagnostics.h"
#include "video_core/buffer_cache/page_heat.h"
#include "video_core/amdgpu/pm4_stats.h"
#include "video_core/amdgpu/pm4_trace.h"
#include "video_core/renderer_vulkan/draw_skip.h"
#include "video_core/renderer_vulkan/vk_command_recorder.h"
#include "video_core/renderer_vulkan/vk_pipeline_stats.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/memory_diagnostics.h"
#include "video_core/renderdoc_capture.h"
#if defined(SHADPS4_HAS_SCRCPY_CAPTURE_SDK)
#include "video_core/renderer_vulkan/capture_recorder.h"
#endif

namespace Core::Diagnostics {
namespace {

// Formats "<count>" or "unavailable" for a signal, so a build that cannot measure
// a signal never prints a misleading 0 (spec §3.1).
std::string FormatCounter(const AdvanceCounter& c, u64 now) {
    if (!c.available) {
        return "unavailable";
    }
    std::ostringstream out;
    out << c.count;
    if (c.count > 0) {
        out << " (age_ns=" << (now >= c.last_advance_ns ? now - c.last_advance_ns : 0) << ")";
    } else {
        out << " (never)";
    }
    return out.str();
}

std::string FormatStatus(const DiagnosticsSnapshot& snap) {
    std::ostringstream out;
    out << "session: " << (snap.has_session ? "active" : "none") << "\n";
    if (!snap.generation) { out << "snapshot_ns: " << snap.snapshot_ns << "\n"; return out.str(); }
    out << "generation: " << snap.generation << "\n";
    out << "pid: " << snap.pid << "\n";
    out << "phase: " << snap.phase << "\n";
    out << "run_uuid: " << (snap.run_uuid.empty() ? "unknown" : snap.run_uuid) << "\n";
    out << "stage: " << (snap.stage.empty() ? "unknown" : snap.stage) << "\n";
    if (!snap.stop_reason.empty()) {
        out << "stop_reason: " << snap.stop_reason << "\n";
    }
    out << "driver: " << (snap.driver_identity.empty() ? "unavailable" : snap.driver_identity) << "\n";
    if (!snap.terminal_detail.empty()) out << "terminal_detail: " << snap.terminal_detail << "\n";
    out << "snapshot_ns: " << snap.snapshot_ns << "\n";
    for (u32 i = 0; i < kAdvanceSignalCount; ++i) {
        const auto sig = static_cast<AdvanceSignal>(i);
        out << ToString(sig) << ": " << FormatCounter(snap.Counter(sig), snap.snapshot_ns) << "\n";
    }
    return out.str();
}

// Every not-yet-implemented command routes here so the reply is honest and
// uniform. §3.1: never fake success or a receipt.
std::string NotImplemented(std::string_view command) {
    std::ostringstream out;
    out << "status: not-implemented\n";
    out << "command: " << command << "\n";
    out << "detail: backend not wired in this build; no capture/receipt produced\n";
    return out.str();
}

// Formats a RenderDoc capture receipt (spec §3.2). Ready always includes the
// stable file path; failure includes the reason. Never claims Ready without a path.
std::string FormatReceipt(const VideoCore::CaptureReceipt& r) {
    std::ostringstream out;
    out << "status: " << r.command_status << "\n";
    out << "request_id: " << r.request_id << "\n";
    out << "generation: " << r.generation << "\n";
    out << "completed_frames: " << r.completed_frames << "\n";
    out << "cleanup_pending: " << (r.cleanup_pending ? "true" : "false") << "\n";
    out << "coverage: " << r.coverage << "\n";
    out << "first_guest_flip: " << r.first_guest_flip << "\n";
    out << "last_guest_flip: " << r.last_guest_flip << "\n";
    out << "state: " << VideoCore::ToString(r.state) << "\n";
    out << "requested_frames: " << r.requested_frames << "\n";
    if (r.delay_boundaries)
        out << "delay: " << r.skipped_boundaries << "/" << r.delay_boundaries << "\n";
    out << "captures_before: " << r.num_captures_before << "\n";
    out << "captures_after: " << r.num_captures_after << "\n";
    if (!r.run_uuid.empty()) {
        out << "run_uuid: " << r.run_uuid << "\n";
    }
    if (!r.capture_uuid.empty()) {
        out << "capture_uuid: " << r.capture_uuid << "\n";
    }
    if (!r.file_path.empty()) {
        out << "file: " << r.file_path << "\n";
        out << "timestamp: " << r.capture_timestamp << "\n";
        out << "file_size: " << r.file_size << "\n";
        out << "sha256: " << r.file_sha256 << "\n";
        out << "sidecar: " << r.sidecar_path << "\n";
        out << "first_present: " << r.first_present << "\n";
        out << "last_present: " << r.last_present << "\n";
    }
    if (!r.failure_reason.empty()) {
        out << "failure_reason: " << r.failure_reason << "\n";
    }
    return out.str();
}

bool ParseId(std::string_view text, u64& result) {
    if (text.empty()) return false;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), result);
    return ec == std::errc{} && end == text.data() + text.size() && result != 0;
}
// Like ParseId, but zero is a valid count (e.g. "no delay").
bool ParseCount(std::string_view text, u64& result) {
    if (text.empty()) return false;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), result);
    return ec == std::errc{} && end == text.data() + text.size();
}
std::string BadArguments() { return "status: invalid_arguments\n"; }

std::uint64_t NowNs(const MonotonicClockNs& clock) {
    return clock ? clock() : 0;
}

}  // namespace

void RegisterDiagnosticsCommands(spatial::debugbus::DebugCommandRegistry& registry,
                                 DiagnosticsHub& hub, MonotonicClockNs clock) {
#if defined(SHADPS4_TYPED_HLE_HOST)
    registry.Register("pad", "Session-bound controller: capabilities | status | state | release_all",
        [](const std::vector<std::string>& args) {
            return HostRuntime::GlobalPadAdapter().DebugCommand(args);
        });
    registry.Register("guest_executable_export",
        "Export disk executables asynchronously: start [current|absolute_path] | start path_hex HEX | status [id] | cancel id",
        [](const std::vector<std::string>& args) { return ExecutableExport::Command(args); });
    registry.Register("hle_sync", "HLE synchronization metrics: status | dump | start/detail/stop <context>",
        [](const std::vector<std::string>& args) { return HostRuntime::SyncMetrics::Command(args); });
    registry.Register("hle_caller_log",
        "Sampled guest callers of the HLE functions named by debug.shadps4.hle_caller_log: "
        "status | arm [lines]",
        [](const std::vector<std::string>& args) { return HostRuntime::HleCallerLogCommand(args); });
    registry.Register("guest_watchdog",
        "Dump each guest thread's HLE call and guest return chain once no frame was presented for "
        "20 s (default on), or now: status | dump | on | off",
        [](const std::vector<std::string>& args) { return HostRuntime::Watchdog::Command(args); });
    registry.Register("wake_proxy",
        "Wake guest sync waiters from a proxy thread instead of the signalling thread (default "
        "on, debug.shadps4.wake_proxy=0 disables): on | off | spin <us> | status",
        [](const std::vector<std::string>& args) { return HostRuntime::WakeProxy::Command(args); });
    registry.Register("audio_capture",
        "Raw guest PCM per AudioOut port with accept times, saved under log/audio-capture: "
        "start <seconds> | status | save",
        [](const std::vector<std::string>& args) { return HostRuntime::AudioCaptureCommand(args); });
    registry.Register("audio_pacing",
        "Admit guest AudioOut blocks at the block period like the PS4 (default on): on | off | "
        "status",
        [](const std::vector<std::string>& args) { return HostRuntime::AudioPacingCommand(args); });
    registry.Register("guest_affinity",
        "Keep guest threads off the lowest-capacity CPUs (default on with at least four faster "
        "CPUs): on | off | status",
        [](const std::vector<std::string>& args) {
            return HostRuntime::GuestPlacement::Command(args);
        });
    registry.Register("guest_auto_tag", "Guest IR auto tag status | enable/disable <context>",
        [](const std::vector<std::string>& args) { return GuestAutoTag::Command(args); });
    registry.Register("guest_patch", "Guest patch status | enable/disable <context ID>",
        [](const std::vector<std::string>& args) { return GuestPatch::Command(args); });
#endif
#if !defined(SHADPS4_TYPED_HLE_HOST)
    // Same command name as the Android runtime; desktop has no CPU context ID.
    registry.Register("guest_patch",
        "Guest patch status | enable [package|hook|package/hook] | disable [...]",
        [](const std::vector<std::string>& args) {
            return GuestPatch::Desktop::Command(args);
        });
#endif
#if !defined(__ANDROID__)
    registry.Register("audio_out",
        "Desktop audio output ports: status (backend queue, underruns, drops and the "
        "per-channel output peak since the previous status)",
        [](const std::vector<std::string>& args) -> std::string {
            if (args.size() > 1 || (args.size() == 1 && args[0] != "status"))
                return BadArguments();
            return Libraries::AudioOut::DebugStatus();
        });
    // Desktop counterpart of the Android `pad` command for unattended tests: the
    // window does not need focus. Buttons go to Player 1 like a physical press.
    registry.Register("desk_pad",
        "Press Player 1 buttons: <button[,button...]> [hold_ms<=2000] (cross circle square "
        "triangle up down left right options l1 r1 l2 r2 l3 r3 touchpad)",
        [](const std::vector<std::string>& args) -> std::string {
            using Libraries::Pad::OrbisPadButtonDataOffset;
            if (args.empty() || args.size() > 2)
                return BadArguments();
            static const std::pair<std::string_view, OrbisPadButtonDataOffset> names[] = {
                {"cross", OrbisPadButtonDataOffset::Cross},
                {"circle", OrbisPadButtonDataOffset::Circle},
                {"square", OrbisPadButtonDataOffset::Square},
                {"triangle", OrbisPadButtonDataOffset::Triangle},
                {"up", OrbisPadButtonDataOffset::Up},
                {"down", OrbisPadButtonDataOffset::Down},
                {"left", OrbisPadButtonDataOffset::Left},
                {"right", OrbisPadButtonDataOffset::Right},
                {"options", OrbisPadButtonDataOffset::Options},
                {"l1", OrbisPadButtonDataOffset::L1},
                {"r1", OrbisPadButtonDataOffset::R1},
                {"l2", OrbisPadButtonDataOffset::L2},
                {"r2", OrbisPadButtonDataOffset::R2},
                {"l3", OrbisPadButtonDataOffset::L3},
                {"r3", OrbisPadButtonDataOffset::R3},
                {"touchpad", OrbisPadButtonDataOffset::TouchPad}};
            std::vector<OrbisPadButtonDataOffset> buttons;
            std::string_view list = args[0];
            while (!list.empty()) {
                const auto comma = list.find(',');
                const auto name = list.substr(0, comma);
                const auto it = std::ranges::find_if(names, [&](const auto& n) { return n.first == name; });
                if (it == std::end(names))
                    return BadArguments();
                buttons.push_back(it->second);
                list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
            }
            u64 hold = 150;
            if (args.size() == 2) {
                const auto [end, ec] =
                    std::from_chars(args[1].data(), args[1].data() + args[1].size(), hold);
                if (ec != std::errc{} || end != args[1].data() + args[1].size() || hold > 2000)
                    return BadArguments();
            }
            auto& controllers = *Common::Singleton<Input::GameControllers>::Instance();
            for (const auto b : buttons)
                controllers[0]->Button(b, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(hold));
            for (const auto b : buttons)
                controllers[0]->Button(b, false);
            return "pressed " + args[0] + " for " + std::to_string(hold) + " ms\n";
        });
#endif
    // Deterministic GPU replay (docs/specs/gpu-replay-20261004.md).
    registry.Register("gpu_replay_capture",
        "[frames=1] [name] -- capture a GPU replay trace from the next frame boundary, written "
        "to CapturesDir/gpu_replay/<name>.sgpurply",
        [](const std::vector<std::string>& args) -> std::string {
            if (args.size() > 2)
                return BadArguments();
            u32 frames = 1;
            if (!args.empty()) {
                const auto [end, ec] =
                    std::from_chars(args[0].data(), args[0].data() + args[0].size(), frames);
                if (ec != std::errc{} || end != args[0].data() + args[0].size())
                    return BadArguments();
            }
            return VideoCore::Replay::Recorder::Instance().Arm(frames,
                                                                args.size() == 2 ? args[1] : "");
        });
    registry.Register("gpu_replay_status", "state, size and timing of the GPU replay capture",
        [](const std::vector<std::string>& args) -> std::string {
            return args.empty() ? VideoCore::Replay::Recorder::Instance().Status()
                                : BadArguments();
        });
    registry.Register("gpu_fences",
        "EOP/EOS/RELEASE_MEM fences: status | completion | parse -- completion writes labels and "
        "raises interrupts once the GPU completed the work before them, parse when the command "
        "processor reads the packet",
        [](const std::vector<std::string>& args) -> std::string {
            auto* liverpool = Libraries::GnmDriver::GetLiverpool();
            return liverpool ? liverpool->FenceCommand(args) : "error: no command processor\n";
        });
    registry.Register("gpu_replay_probe",
        "Diagnostic: one GPU replay capture-start step at the next frame end, no trace: "
        "buffers | images | protect",
        [](const std::vector<std::string>& args) -> std::string {
            return args.size() == 1 ? VideoCore::Replay::Recorder::Instance().Probe(args[0])
                                    : BadArguments();
        });
    registry.Register("gpu_replay_cancel", "stop the armed or running GPU replay capture",
        [](const std::vector<std::string>& args) -> std::string {
            return args.empty() ? VideoCore::Replay::Recorder::Instance().Cancel()
                                : BadArguments();
        });
    registry.Register("thread_priority",
        "Host scheduling weight (nice) of guest and emulator threads: status | reset",
        [](const std::vector<std::string>& args) { return Common::ThreadPriorityCommand(args); });
    registry.Register("audio3d_spatial",
        "Audio3d objects heard from their position (head model, default off, "
        "debug.shadps4.audio3d_spatial=1 starts it on): on | off | front_z +|- | status | reset",
        [](const std::vector<std::string>& args) {
            return Libraries::Audio3d::SpatialCommand(args);
        });
    registry.Register("audio_virtual_surround",
        "8-channel ports on a stereo output placed as seven virtual speakers around the "
        "listener instead of folded down (default off, debug.shadps4.virtual_surround=1 starts "
        "it on): on | off | status",
        [](const std::vector<std::string>& args) {
            return Libraries::AudioOut::VirtualSurroundCommand(args);
        });
    registry.Register("pad_vibration",
        "Controller vibration requested by the game: status | test LARGE SMALL [HANDLE]",
        [](const std::vector<std::string>& args) {
            return Libraries::Pad::Vibration::Command(args);
        });
#if defined(__ANDROID__)
    registry.Register("audio_limiter",
        "Output limiter of the Android audio device (default on, debug.shadps4.audio_limiter=0 "
        "starts it off): on | off | status",
        [](const std::vector<std::string>& args) {
            return Libraries::AudioOut::OutputLimiterCommand(args);
        });
    registry.Register("audio_device",
        "Android audio device: status | stall (stop its callbacks without an error callback, "
        "as an AAudio client timeout does; the stream should be reopened)",
        [](const std::vector<std::string>& args) {
            return Libraries::AudioOut::OutputDeviceCommand(args);
        });
    registry.Register("xr_cinema", "Cinema environment World: status | world <tv-lounge|dusk-terrace|dark-room|seaside|void|off>",
        [](const auto& args) { return Vulkan::OpenXr::CinemaEnvironmentCommand(args); });
    registry.Register("xr_status", "PSV status: status | visible on/off | gi on/off | theme graphite/pearl/blue | recenter | indicator auto/off/running/standby/charging/charge_low/notification",
        [](const auto& args) { return Vulkan::OpenXr::StatusSceneCommand(args); });
    registry.Register("xr_render", "XR reconstruction: status | filter off/fsr1/sgsr1 | foveation off/fixed/eye_tracked", [](const auto& args) {
        using namespace Vulkan::HostPasses;
        auto options=GetSpatialOptions();
        if(args.empty() || (args.size()==1 && args[0]=="status"))return SpatialStatus();
        if(args.size()!=2)return BadArguments();
        if(args[0]=="filter") {
            if(args[1]=="off")options.filter=SpatialFilter::Off;
            else if(args[1]=="fsr1")options.filter=SpatialFilter::Fsr1;
            else if(args[1]=="sgsr1")options.filter=SpatialFilter::Sgsr1;
            else return BadArguments();
        } else if(args[0]=="foveation") {
            if(args[1]=="off")options.foveation=spatial::foveation::Mode::Off;
            else if(args[1]=="fixed")options.foveation=spatial::foveation::Mode::Fixed;
            else if(args[1]=="eye_tracked")options.foveation=spatial::foveation::Mode::EyeTracked;
            else return BadArguments();
        } else if(args[0]=="density_debug") {
            if(args[1]=="on")options.debug=true;
            else if(args[1]=="off")options.debug=false;
            else return BadArguments();
        } else return BadArguments();
        SetSpatialOptions(options);return SpatialStatus();
    });
    registry.Register("xr_tracking", "OpenXR head/eyes/grip/aim in LOCAL metres; status | "
        "seat on|off (VrTracker results 1.5 m in front of the PS camera, default on) | "
        "ds4_offset X Y Z (right-controller DualShock 4 middle in grip axes, metres)",
        [](const auto& args) {
        if (args.size() == 2 && args[0] == "seat" && (args[1] == "on" || args[1] == "off")) {
            HostRuntime::SetTrackerSeatOffset(args[1] == "on");
            return std::string{"seat="} + args[1] + "\n";
        }
        if (args.size() == 4 && args[0] == "ds4_offset") {
            std::array<float, 3> offset{};
            for (unsigned i = 0; i < 3; ++i) {
                char* end = nullptr;
                offset[i] = std::strtof(args[i + 1].c_str(), &end);
                if (!end || *end || !std::isfinite(offset[i]) || std::abs(offset[i]) > 0.5f)
                    return BadArguments();
            }
            HostRuntime::SetDs4RightOffset(offset);
        } else if (!args.empty() && (args.size() != 1 || args[0] != "status")) {
            return BadArguments();
        }
        const auto s = HostRuntime::GuestVrSensor::Instance().Read();
        std::ostringstream out;
        const auto right = HostRuntime::Ds4RightOffset();
        out << "ds4_right_offset(grip axes, m)=" << right[0] << ',' << right[1] << ',' << right[2]
            << ' ';
        out << "seat_offset=" << HostRuntime::TrackerSeatOffset()
            << " ds4_source=" << int(HostRuntime::GetDs4PoseSource()) << '\n';
        out << "openxr=" << s.openxr << " running=" << s.hardware.running
            << " focused=" << s.hardware.focused << " predicted_ns=" << s.hardware.predicted_ns << '\n';
        const auto pose = [&](const char* name, const auto& p) {
            out << name << " valid=" << p.orientation_valid << ',' << p.position_valid
                << " p=" << p.position[0] << ',' << p.position[1] << ',' << p.position[2]
                << " q=" << p.orientation[0] << ',' << p.orientation[1] << ','
                << p.orientation[2] << ',' << p.orientation[3] << '\n';
        };
        pose("head", s.hardware.head);
        for (unsigned i = 0; i < 2; ++i) {
            out << (i ? "right" : "left") << " active=" << s.hardware.hands[i].active << '\n';
            pose("eye", s.hardware.eyes[i]);
            pose("grip (runtime palm)", s.hardware.hands[i].grip);
            pose("Move (virtual sphere)", HostRuntime::VrGeometry::MoveSpherePose(s.hardware.hands[i].grip));
            pose("aim (XR UI ray)", s.hardware.hands[i].aim);
        }
        return out.str();
    });
    registry.Register("xr_mirror",
        "Android window mirror while XR presents (default off: the headset image goes to "
        "the OpenXR runtime only; a canvas recording draws it regardless): status | on | off",
        [](const auto& args) { return Vulkan::OpenXr::MirrorCommand(args); });
    registry.Register("xr_frame_copy",
        "XR swapchain copies: status | new (repeat runtime frames reuse the last released "
        "image, default) | every (copy on every runtime frame; debug.shadps4.xr_copy_every_frame=1)",
        [](const auto& args) { return Vulkan::OpenXr::FrameCopyCommand(args); });
    registry.Register("xr_error", "XR error presentation status", [](const auto& args) {
        if (!args.empty() && (args.size() != 1 || args[0] != "status")) return BadArguments();
        return Vulkan::OpenXr::ErrorStatus();
    });
#endif
    // debug_status: non-blocking hub snapshot.
    registry.Register(
        "debug_status", "Show session/advance status (non-blocking)",
        [&hub, clock](const std::vector<std::string>&) {
            DiagnosticsSnapshot snap;
            hub.QuerySnapshot(snap, clock ? clock() : 0);
            return FormatStatus(snap);
        });

    registry.Register("gpu_reshape_status", "Sampled GPU Reshape status (no SDK/GPU waits)",
        [](const std::vector<std::string>&) { return GpuReshape::StatusSnapshot(); });

    registry.Register("internal_scale", "Configured physical image scale (restart required to change)",
        [](const std::vector<std::string>& args) {
            if (!args.empty() && (args.size() != 1 || args[0] != "status")) return BadArguments();
            return VideoCore::MemoryDiagnostics::PolicyStatus();
        });

    registry.Register("srt_batch",
        "Batched SRT (shader user-data) guest reads: status | on | off | verify on|off",
        [](const std::vector<std::string>& args) { return Core::MemoryManager::SrtReadBatch::Command(args); });
    registry.Register("pass_log",
        "Render pass instance log (default off): start [passes] | status | dump | stop",
        [](const std::vector<std::string>& args) { return Vulkan::Scheduler::PassLogCommand(args); });
    registry.Register("draw_log",
                      "Bounded per-draw GPU diagnostic (requires gpu_timing detail): start [draws] "
                      "| status | dump | stop",
                      [](const std::vector<std::string>& args) {
                          return Vulkan::Scheduler::DrawLogCommand(args);
                      });
    registry.Register("dispatch_log",
                      "Bounded per-dispatch GPU diagnostic keyed by guest compute shader hash "
                      "(requires gpu_timing detail): start [dispatches] | status | summary | "
                      "dump | stop",
                      [](const std::vector<std::string>& args) {
                          return Vulkan::Scheduler::DispatchLogCommand(args);
                      });
    registry.Register("pipeline_cache",
        "Shader/pipeline compile counts and times, driver pipeline cache hits, disk preload and "
        "driver cache file: status",
        [](const std::vector<std::string>& args) { return Vulkan::PipelineStats::Command(args); });
    registry.Register("vk_recorder",
        "Deferred Vulkan command recording thread: status | on | off (applies at the next "
        "submission) | hoist on|off | batch on|off | submit on|off (the recording thread "
        "ends command buffers, default on)",
        [](const std::vector<std::string>& args) { return Vulkan::CommandRecorder::Command(args); });
    registry.Register("pm4_stats",
        "Guest command buffer structure census (default off): start [detailed_frames] | status | stop",
        [](const std::vector<std::string>& args) { return AmdGpu::Pm4Stats::Command(args); });
    registry.Register("upload_diag",
        "Texture re-upload diagnostics (default off): start [log_lines] | status | stop | ignore_storage_dirty on|off | fill_clear on|off | raw_sync on|off | raw_copy on|off | htile_copy on|off | dma_bounds on|off | depth_copy maint8|buffer | stream_host on|off | stream_dma on|off | texture_bind_cache on|off | gpu_flag on|off | watch_stream on|off [cycles]",
        [](const std::vector<std::string>& args) { return VideoCore::UploadDiagnostics::Command(args); });

    registry.Register("perf_hint",
        "Android dynamic performance hint session over chosen threads, fed with the game-frame "
        "interval (default off): on guest|<tid>,<tid>... [target_ms] | off | status",
        [](const std::vector<std::string>& args) { return Common::PerformanceHint::Command(args); });

    registry.Register("page_heat",
        "Per-page buffer uploads from CPU writes and resident lookups per frame (default off): "
        "on | off | reset | status",
        [](const std::vector<std::string>& args) { return VideoCore::PageHeat::Command(args); });

    registry.Register("log_stats",
        "Written log lines per call site and class (nothing is dropped): status [top]",
        [](const std::vector<std::string>& args) { return Common::Log::Stats::Command(args); });
    registry.Register("log_filter",
        "Per-class log levels for this session: no args shows them | "
        "<class>:<level> ... (e.g. *:info Kernel.Vmm:warning)",
        [](const std::vector<std::string>& args) { return Common::Log::FilterCommand(args); });

    registry.Register("hle_guest_copy",
        "Copy-shader HLE also writes its exact destination regions to guest memory: "
        "status | on | off",
        [](const std::vector<std::string>& args) { return Vulkan::HleGuestCopyCommand(args); });

    registry.Register("guest_write_watch",
        "GPU-produced writes into guest memory matching a 64-bit pattern (default four FP16 "
        "NaNs) or overlapping a range (default off): start [pattern_hex] | range <address> "
        "<bytes> | status | dump [count] | stop",
        [](const std::vector<std::string>& args) { return Core::GuestWriteWatch::Command(args); });

    registry.Register("vm_free_index",
        "MemoryManager::Free direct-mapping lookup: status | verify on|off",
        [](const std::vector<std::string>& args) {
            return Core::Memory::Instance()->FreeIndexControl(args);
        });

    registry.Register("memory_lock",
        "Guest mapping lock: waits (shared/exclusive, GPU thread/other), writer holds by "
        "operation, waiter spin mode: status | reset | spin syscall|pause|timed [us]",
        [](const std::vector<std::string>& args) {
            return Core::Memory::Instance()->LockControl(args);
        });

    registry.Register("memory_describe",
        "Guest address: mapping, physical address, aliases, recent mapping changes and bytes: "
        "<address> [bytes<=256]",
        [](const std::vector<std::string>& args) -> std::string {
            if (args.empty() || args.size() > 2) return BadArguments();
            u64 address = 0;
            u64 count = 64;
            const auto parse = [](const std::string& text, u64& out) {
                const bool hex = text.starts_with("0x") || text.starts_with("0X");
                const char* begin = text.data() + (hex ? 2 : 0);
                const auto [end, ec] = std::from_chars(begin, text.data() + text.size(), out,
                                                       hex ? 16 : 10);
                return ec == std::errc{} && end == text.data() + text.size();
            };
            if (!parse(args[0], address) || (args.size() == 2 && !parse(args[1], count)) ||
                count == 0 || count > 256) {
                return BadArguments();
            }
            auto* memory = Core::Memory::Instance();
            std::string out = fmt::format("address {:#x}: {}\n", address,
                                          memory->DescribeForCrash(address));
            std::vector<u8> bytes(count);
            if (memory->TryCopySparseMemory(address, bytes.data(), count)) {
                for (u64 row = 0; row < count; row += 16) {
                    out += fmt::format("  +{:#04x}:", row);
                    for (u64 i = row; i < std::min(row + 16, count); ++i) {
                        out += fmt::format(" {:02x}", bytes[i]);
                    }
                    out += "\n";
                }
            } else {
                out += "  <not readable>\n";
            }
            const VAddr addresses[] = {address};
            for (const auto& line : memory->DescribeMappingHistoryForCrash(addresses)) {
                out += fmt::format("  mapping {}\n", line);
            }
            return out;
        });

    registry.Register("srt_gate",
        "SRT walk gating measurement (every walk still runs): on | off | status | reset",
        [](const std::vector<std::string>& args) {
            if (args.size() > 1)
                return BadArguments();
            const std::string sub = args.empty() ? "status" : args[0];
            if (sub == "on" || sub == "off") {
                Shader::SrtGateDiag::enabled.store(sub == "on");
            } else if (sub == "reset") {
                Shader::SrtGateDiag::Reset();
            } else if (sub != "status") {
                return BadArguments();
            }
            return Shader::SrtGateDiag::Status();
        });

    registry.Register("srt_plan",
        "SRT walk execution: plan (prepared steps) | interpret (command interpreter) | verify "
        "(both, count differences) | status",
        [](const std::vector<std::string>& args) {
            using Mode = Shader::PortableSrt::RunMode;
            if (args.size() > 1)
                return BadArguments();
            const std::string sub = args.empty() ? "status" : args[0];
            if (sub == "plan" || sub == "interpret" || sub == "verify") {
                const Mode mode = sub == "plan"        ? Mode::Plan
                                  : sub == "interpret" ? Mode::Interpret
                                                       : Mode::Verify;
                Shader::PortableSrt::run_mode.store(static_cast<u32>(mode));
            } else if (sub != "status") {
                return BadArguments();
            }
            constexpr const char* Names[] = {"interpret", "plan", "verify"};
            const u32 mode = Shader::PortableSrt::run_mode.load();
            auto& stats = Shader::PortableSrt::run_stats;
            return fmt::format("srt_plan mode={} verified={} mismatches={}\n",
                               Names[mode < 3 ? mode : 1], stats.verified.load(),
                               stats.mismatches.load());
        });

    registry.Register("gpu_memory", "GPU allocation snapshot: request | status (no GPU waits)",
        [](const std::vector<std::string>& args) {
            if (args.size() > 1 || (!args.empty() && args[0] != "request" && args[0] != "status"))
                return BadArguments();
            return VideoCore::MemoryDiagnostics::Read(args.empty() || args[0] == "request");
        });

    registry.Register("draw_skip",
                      "Drop draws by vertex/fragment shader hash (default none): status | add "
                      "<hash>... | remove <hash>... | clear",
                      [](const std::vector<std::string>& args) {
                          return Vulkan::DrawSkip::Command(args);
                      });

    registry.Register(
        "gpu_images",
        "Cached GPU images: list | dump <image-uid> [layer] | before <image-uid> <graphics-shader-hash> "
        "[layer] | cancel | status; dump waits for GPU, max 32 MiB",
        [](const std::vector<std::string>& args) {
            if (args.size() == 1 && args[0] == "cancel")
                return VideoCore::MemoryDiagnostics::CancelImage();
            if (args.size() == 1 && args[0] == "status")
                return VideoCore::MemoryDiagnostics::Images(false);
            if (args.size() == 1 && args[0] == "list")
                return VideoCore::MemoryDiagnostics::Images(true);
            const bool before = !args.empty() && args[0] == "before";
            if ((!before && ((args.size() != 2 && args.size() != 3) || args[0] != "dump")) ||
                (before && args.size() != 3 && args.size() != 4))
                return BadArguments();
            try {
                size_t used{};
                const auto address = std::stoull(args[1], &used, 0);
                if (!address || used != args[1].size())
                    return BadArguments();
                unsigned long long layer = 0;
                unsigned long long shader = 0;
                if (before) {
                    shader = std::stoull(args[2], &used, 0);
                    if (!shader || used != args[2].size())
                        return BadArguments();
                }
                const size_t layer_arg = before ? 3 : 2;
                if (args.size() > layer_arg) {
                    layer = std::stoull(args[layer_arg], &used, 0);
                    if (used != args[layer_arg].size() || layer > 0xffff)
                        return BadArguments();
                }
                return VideoCore::MemoryDiagnostics::Images(true, address,
                                                            static_cast<unsigned>(layer), shader);
            } catch (const std::exception&) {
                return BadArguments();
            }
        });

    registry.Register("shading_quality", "Transient guest shading quality: low | medium | high | status (FDM stays off)",
        [](const std::vector<std::string>& args) {
            if (args.size() > 1) return BadArguments();
            const auto sub = args.empty() ? "status" : args[0];
            if (sub == "low") EmulatorSettings.SetGuestShadingQuality(0);
            else if (sub == "medium") EmulatorSettings.SetGuestShadingQuality(1);
            else if (sub == "high") EmulatorSettings.SetGuestShadingQuality(2);
            else if (sub != "status") return BadArguments();
            return std::string("guest_shading_quality=") +
                   std::to_string(EmulatorSettings.GetGuestShadingQuality()) +
                   " FDM=off (requested quality; per-pipeline fallback may apply)\n";
        });

    registry.Register("gpu_timing", "Litep device timestamp queries: start (coarse) | detail (render passes) | stop | status",
        [](const auto& args) { return Common::Profiler::GpuTimingControl(args); });
    registry.Register("profiler_ring_gpu", "GPU timestamps in the shared ring: start | detail | stop | status (alias of gpu_timing)",
        [](const auto& args) { return Common::Profiler::GpuTimingControl(args); });
    registry.Register("profiler_ring", "LiteTrace ring: status | start | stop | dump [frames, 0=all] | fine on|off (per-draw GPU-thread scopes) | "
                      "slow status|stop|dump <id>|start [factor=2 window_ms=2000 samples=30 min_ms=0 pre=5 post=2 "
                      "cooldown_ms=1000 count=8 mib=8] (captures frames slower than factor x the recent mean; frames "
                      "are guest sceGnmSubmitDone epochs; dumps go to <log>/profiler/slow-*.prof)",
        [](const std::vector<std::string>& args) { return Common::Profiler::Control(args); });
    registry.Register("profiler_capture", "LiteTrace streaming: status | file/socket [max_mib] [seconds] | stop",
        [](const std::vector<std::string>& args) { return Common::Profiler::CaptureControl(args); });

    registry.Register("pipeline_handoff", "Bounded concurrency evidence: start [100..10000 ms] | status | stop | dump",
        [&hub, clock](const std::vector<std::string>& args) {
            DiagnosticsSnapshot snapshot;
            hub.QuerySnapshot(snapshot, NowNs(clock));
            return Handoff::Control(args, snapshot);
        });

    // renderdoc_status: whether the RenderDoc API is loaded (see the loader
    // repair). Capture itself is a later backend.
    registry.Register(
        "renderdoc_status", "Show whether the RenderDoc API is loaded",
        [](const std::vector<std::string>&) {
            std::ostringstream out;
            out << "renderdoc_api_loaded: " << (VideoCore::IsRenderDocLoaded() ? "true" : "false")
                << "\n";
            out << "capture_backend: coordinator\n";
            return out.str();
        });

    // renderdoc_capture [frames]: arm a request/receipt capture (spec §3.2). The
    // coordinator advances at real present boundaries; this returns the initial
    // receipt (armed, or failed if RenderDoc is absent).
    registry.Register(
        "renderdoc_capture", "renderdoc_capture [frames] [delay] -- arm a frame capture, starting after delay presents",
        [&hub, clock](const std::vector<std::string>& args) {
            u64 frames = 1, delay = 0;
            if (args.size() > 2 || (!args.empty() && !ParseId(args[0], frames)) || frames > 8 ||
                (args.size() == 2 && !ParseCount(args[1], delay)))
                return BadArguments();
            DiagnosticsSnapshot snap;
            hub.QuerySnapshot(snap, NowNs(clock));
            const auto r = VideoCore::GetCaptureCoordinator().Arm(
                static_cast<u32>(frames), snap.has_session ? snap.generation : 0,
                snap.run_uuid, NowNs(clock), VideoCore::CaptureBoundary::HostPresent,
                static_cast<u32>(std::min<u64>(delay, 1'000'000)));
            return FormatReceipt(r);
        });

    registry.Register("renderdoc_guest_capture", "renderdoc_guest_capture [frames] [delay] -- capture complete guest flip intervals, starting after delay flips",
        [&hub, clock](const std::vector<std::string>& args) {
            u64 frames = 1, delay = 0;
            if (args.size() > 2 || (!args.empty() && !ParseId(args[0], frames)) || frames > 8 ||
                (args.size() == 2 && !ParseCount(args[1], delay)))
                return BadArguments();
            DiagnosticsSnapshot snap;
            hub.QuerySnapshot(snap, NowNs(clock));
            return FormatReceipt(VideoCore::GetCaptureCoordinator().Arm(
                static_cast<u32>(frames), snap.has_session ? snap.generation : 0,
                snap.run_uuid, NowNs(clock), VideoCore::CaptureBoundary::GuestFlip,
                static_cast<u32>(std::min<u64>(delay, 1'000'000))));
        });

    // renderdoc_capture_status [request_id]: query the current or a specific
    // request's receipt without blocking.
    registry.Register(
        "renderdoc_capture_status", "renderdoc_capture_status [request_id]",
        [clock](const std::vector<std::string>& args) {
            auto& coord = VideoCore::GetCaptureCoordinator();
            if (args.empty()) {
                return FormatReceipt(coord.Query(NowNs(clock)));
            }
            u64 id{};
            if (args.size() != 1 || !ParseId(args[0], id)) return BadArguments();
            return FormatReceipt(coord.Query(id, NowNs(clock)));
        });

    registry.Register(
        "renderdoc_capture_cancel", "renderdoc_capture_cancel <request_id> [generation]",
        [&hub, clock](const std::vector<std::string>& args) {
            u64 id{}, generation{};
            if (args.empty() || args.size() > 2 || !ParseId(args[0], id)) return BadArguments();
            DiagnosticsSnapshot snap;
            hub.QuerySnapshot(snap, NowNs(clock));
            generation = snap.generation;
            if (args.size() == 2 && !ParseId(args[1], generation)) return BadArguments();
            return FormatReceipt(VideoCore::GetCaptureCoordinator().Cancel(id, generation));
        });

    registry.Register("overlay", "overlay status | show | hide | simple | summary | detail | controls | text small|medium|large",
        [&hub, clock](const std::vector<std::string>& args) {
            const auto sub = args.empty() ? "status" : args[0];
            if (sub == "text" && args.size() == 2 &&
                (args[1] == "small" || args[1] == "medium" || args[1] == "large")) {
                StatusOverlayMailbox().Request("text " + args[1]);
            } else if (args.size() <= 1 && (sub == "show" || sub == "hide" || sub == "simple" ||
                       sub == "summary" || sub == "detail" || sub == "controls")) {
                StatusOverlayMailbox().Request(sub);
            } else if (sub != "status" || args.size() > 1) return BadArguments();
            DiagnosticsSnapshot snap;
            hub.QuerySnapshot(snap, NowNs(clock));
            std::ostringstream out;
            if (sub != "status") out << "request: queued\n";
            out << "overlay: " << (status_overlay_enabled.load() ? "shown" : "hidden") << "\n";
            out << "overlay_redraw: " << FormatCounter(snap.Counter(AdvanceSignal::OverlayRedraw), snap.snapshot_ns) << "\n";
            out << "session: " << (snap.has_session ? "session_active" : "no_session") << "\n";
            return out.str();
        });

    // The keyboard screenshot shortcuts, reachable without a window: "overlays" includes the
    // host ImGui layers (status overlay, dialogs), "game" is the guest frame alone.
    registry.Register("screenshot", "screenshot overlays|game -- save the next presented frame as a "
                      "PNG under the user screenshots directory",
        [](const std::vector<std::string>& args) {
            const std::string kind = args.empty() ? "overlays" : args[0];
            if (args.size() > 1 || (kind != "overlays" && kind != "game")) return BadArguments();
            VideoCore::RequestScreenshot(kind == "game" ? VideoCore::ScreenshotRequest::GameOnly
                                                        : VideoCore::ScreenshotRequest::WithOverlays);
            std::ostringstream out;
            out << "request: queued\nkind: " << kind << "\ndirectory: "
                << Common::FS::PathToUTF8String(
                       Common::FS::GetUserPath(Common::FS::PathType::ScreenshotsDir))
                << "\n";
            return out.str();
        });

    // Guest GPU command trace: one bounded capture of PM4 packets, decoded actions and
    // host consequences (video_core/amdgpu/pm4_trace.h); both names drive it.
    for (const char* name : {"gpu_command_trace", "guest_command_trace"}) {
        registry.Register(
            name,
            "status | arm [frames=2] [delay=0] [max_mib=64] | save | cancel -- PM4 + guest "
            "action trace, written to CapturesDir/gpu-trace",
            [&hub, clock](const std::vector<std::string>& args) {
                DiagnosticsSnapshot snap;
                hub.QuerySnapshot(snap, NowNs(clock));
                AmdGpu::Pm4Trace::Identity id{snap.run_uuid, snap.pid, snap.generation,
                                              snap.driver_identity};
                return AmdGpu::Pm4Trace::Command(args, id, NowNs(clock));
            });
    }

#if defined(SHADPS4_HAS_SCRCPY_CAPTURE_SDK)
    // Foundation's capture protocol (foundation/docs/guides/emulator-capture.md).
    registry.Register("capture_screenshot", "request TOKEN [left|right|both] | status|cancel TOKEN -- "
                      "lossless PNG of the final RT, or of the XR view per eye (capture_source)",
        [](const std::vector<std::string>& args) {
            return Vulkan::HandleEmbeddedCaptureCommand("capture_screenshot", args);
        });
    registry.Register("capture_video", "capture_video [start [EYE]|start_live TOKEN [EYE]|stop|status] -- "
                      "H.264 of the final RT, or of the XR view (file or live socket)",
        [](const std::vector<std::string>& args) {
            return Vulkan::HandleEmbeddedCaptureCommand("capture_video", args);
        });
    registry.Register("capture_source", "capture_source [canvas|xr|status] -- what capture_screenshot/"
                      "capture_video encode: game canvas, or the XR cinema per eye (undistorted)",
        [](const std::vector<std::string>& args) {
            return Vulkan::HandleEmbeddedCaptureCommand("capture_source", args);
        });
    registry.Register("capture_config", "capture_config [video_bit_rate=8M] [max_size=1024] [max_fps=30] "
                      "[i_frame_interval=2] | reset | status -- recording settings, as scrcpy's",
        [](const std::vector<std::string>& args) {
            return Vulkan::HandleEmbeddedCaptureCommand("capture_config", args);
        });
#endif

    // Commands whose backends are not built yet. Registered so help/schema is
    // complete and callers get an honest, uniform reply -- never a faked success.
    static constexpr const char* kPending[] = {
        "guest_screenshot",
        "guest_screenshot_status",
        "performance_capture",
        "performance_capture_status",
        "performance_capture_cancel",
    };
    for (const char* name : kPending) {
        const std::string command{name};
        registry.Register(command, "(backend not implemented yet)",
                          [command](const std::vector<std::string>&) {
                              return NotImplemented(command);
                          });
    }
}

}  // namespace Core::Diagnostics
