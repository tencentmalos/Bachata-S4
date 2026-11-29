#include "video_core/renderer_vulkan/host_passes/spatial_upscale.h"
#if defined(__ANDROID__)
#include "video_core/renderer_vulkan/openxr/runtime.h"
#endif
// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/emulator_settings.h"
#include <bit>
#include <sstream>
#include <string_view>
#include <boost/container/static_vector.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include "common/assert.h"
#include "common/debug.h"
#include "common/types.h"
#include "common/thread.h"
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include "frontend/window.h"
#include "imgui/renderer/imgui_core.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"

#include <vk_mem_alloc.h>
#include "video_core/vma_diagnostics.h"

namespace Vulkan {

namespace {

std::vector<vk::PhysicalDevice> EnumeratePhysicalDevices(vk::UniqueInstance& instance) {
    auto [devices_result, devices] = instance->enumeratePhysicalDevices();
    ASSERT_MSG(devices_result == vk::Result::eSuccess, "Failed to enumerate physical devices: {}",
               vk::to_string(devices_result));
    return std::move(devices);
}

std::vector<std::string> GetSupportedExtensions(vk::PhysicalDevice physical) {
    const auto [extensions_result, extensions] = physical.enumerateDeviceExtensionProperties();
    if (extensions_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Could not query supported extensions: {}",
                  vk::to_string(extensions_result));
        return {};
    }
    std::vector<std::string> supported_extensions;
    supported_extensions.reserve(extensions.size());
    for (const auto& extension : extensions) {
        supported_extensions.emplace_back(extension.extensionName.data());
    }
    return supported_extensions;
}

vk::FormatProperties3 GetFormatProperties(vk::PhysicalDevice physical, vk::Format format) {
    vk::FormatProperties3 properties3{};
    vk::FormatProperties2 properties2 = {
        .pNext = &properties3,
    };
    physical.getFormatProperties2(format, &properties2);
    return properties3;
}

std::unordered_map<vk::Format, vk::FormatProperties3> GetFormatProperties(
    vk::PhysicalDevice physical) {
    std::unordered_map<vk::Format, vk::FormatProperties3> format_properties;
    for (const auto& format_info : LiverpoolToVK::SurfaceFormats()) {
        const auto format = format_info.vk_format;
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    for (const auto& format_info : LiverpoolToVK::DepthFormats()) {
        const auto format = format_info.vk_format;
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    // Other miscellaneous formats, e.g. for color buffers, swizzles, or compatibility
    static constexpr std::array misc_formats = {
        vk::Format::eA2R10G10B10UnormPack32,
        vk::Format::eB8G8R8A8Unorm,
        vk::Format::eB8G8R8A8Srgb,
        vk::Format::eD24UnormS8Uint,
    };
    for (const auto& format : misc_formats) {
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    return format_properties;
}

std::string GetReadableVersion(u32 version) {
    return fmt::format("{}.{}.{}", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version),
                       VK_VERSION_PATCH(version));
}

} // Anonymous namespace

static std::unique_lock<std::mutex> AcquireDispatcher() {
#if defined(__ANDROID__)
    static std::mutex mutex;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock())
        throw std::runtime_error("Android Vulkan renderer is already active");
    return lock;
#else
    return {};
#endif
}

// SHADPS4_VK_DISABLE_EXTENSIONS / debug.shadps4.vk_disable_extensions: a comma-separated
// list of device extensions to treat as unsupported. Reproduces the fallback paths of
// drivers (or capture layers such as RenderDoc) that lack them on any GPU.
static std::vector<std::string> DisabledDeviceExtensions() {
    std::string list;
    if (const char* value = std::getenv("SHADPS4_VK_DISABLE_EXTENSIONS")) {
        list = value;
    }
#ifdef __ANDROID__
    char prop[PROP_VALUE_MAX]{};
    if (__system_property_get("debug.shadps4.vk_disable_extensions", prop) > 0) {
        list += list.empty() ? "" : ",";
        list += prop;
    }
#endif
    std::vector<std::string> names;
    for (std::string_view rest{list}; !rest.empty();) {
        const auto comma = rest.find(',');
        std::string_view name = rest.substr(0, comma);
        while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
        while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
        if (!name.empty()) {
            names.emplace_back(name);
        }
        rest.remove_prefix(comma == std::string_view::npos ? rest.size() : comma + 1);
    }
    return names;
}

static const char* DeviceTypeName(vk::PhysicalDeviceType type) {
    switch (type) {
    case vk::PhysicalDeviceType::eIntegratedGpu:
        return "integrated";
    case vk::PhysicalDeviceType::eDiscreteGpu:
        return "discrete";
    case vk::PhysicalDeviceType::eVirtualGpu:
        return "virtual";
    case vk::PhysicalDeviceType::eCpu:
        return "CPU";
    default:
        return "other";
    }
}

static VideoCore::ScalePolicySnapshot CaptureScalePolicy() {
    const auto flag = [](const char* env, [[maybe_unused]] const char* property) {
        const char* value = std::getenv(env);
        bool enabled = value && std::string_view(value) == "1";
#ifdef __ANDROID__
        char prop[PROP_VALUE_MAX]{};
        __system_property_get(property, prop);
        enabled |= std::string_view(prop) == "1";
#endif
        return enabled;
    };
    return {VideoCore::InternalScale::FromPercent(EmulatorSettings.GetInternalScalePercent()).eighths,
            static_cast<VideoCore::TextureQuality>(EmulatorSettings.GetTextureQuality()),
            flag("SHADPS4_LEGACY_RESOURCE_SCALE", "debug.shadps4.legacy_resource_scale"),
            flag("SHADPS4_SCALE_SIDE_EFFECT_PASSES", "debug.shadps4.scale_side_effect_passes"),
            !flag("SHADPS4_FUSED_READBACK_OFF", "debug.shadps4.fused_readback_off"),
            !flag("SHADPS4_SCALED_STORAGE_OFF", "debug.shadps4.scaled_storage_off")};
}

Instance::Instance(bool enable_validation, bool enable_crash_diagnostic, DriverLease driver_)
    : scale_policy{CaptureScalePolicy()}, force_disable_msaa{EmulatorSettings.IsMsaaDisabled()}, dispatcher_lease{AcquireDispatcher()}, driver{std::move(driver_)},
      instance{CreateInstance(Frontend::WindowSystemType::Headless, enable_validation,
                              enable_crash_diagnostic, driver)},
      physical_devices{EnumeratePhysicalDevices(instance)} {}

Instance::Instance(Frontend::Window& window, s32 physical_device_index,
                   bool enable_validation /*= false*/, bool enable_crash_diagnostic /*= false*/,
                   DriverLease driver_)
    : scale_policy{CaptureScalePolicy()}, force_disable_msaa{EmulatorSettings.IsMsaaDisabled()}, dispatcher_lease{AcquireDispatcher()}, driver{std::move(driver_)},
#if defined(__ANDROID__)
      xr_runtime{OpenXr::Runtime::Create()},
#endif
      instance{CreateInstance(window.GetWindowInfo().type, enable_validation,
                              enable_crash_diagnostic, driver, xr_runtime.get())},
      physical_devices{EnumeratePhysicalDevices(instance)} {
    if (enable_validation) {
        debug_callback = CreateDebugCallback(*instance);
    } else {
        debug_callback = CreateDriverMessageCallback(*instance);
    }
    const std::size_t num_physical_devices = static_cast<u16>(physical_devices.size());
    ASSERT_MSG(num_physical_devices > 0, "No physical devices found");
    LOG_INFO(Render_Vulkan, "Found {} physical devices", num_physical_devices);

    if (physical_device_index < 0) {
        std::vector<
            std::tuple<size_t, vk::PhysicalDeviceProperties2, vk::PhysicalDeviceMemoryProperties>>
            properties2{};
        for (auto const& physical : physical_devices) {
            properties2.emplace_back(properties2.size(), physical.getProperties2(),
                                     physical.getMemoryProperties());
        }
        std::sort(properties2.begin(), properties2.end(), [](const auto& left, const auto& right) {
            const vk::PhysicalDeviceProperties& left_prop = std::get<1>(left).properties;
            const vk::PhysicalDeviceProperties& right_prop = std::get<1>(right).properties;
            const bool left_supports_api = left_prop.apiVersion >= TargetVulkanApiVersion;
            const bool right_supports_api = right_prop.apiVersion >= TargetVulkanApiVersion;
            if (left_supports_api != right_supports_api) {
                return left_supports_api;
            }

            const bool left_is_discrete =
                left_prop.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
            const bool right_is_discrete =
                right_prop.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
            if (left_is_discrete != right_is_discrete) {
                return left_is_discrete;
            }

            // Software renderers advertise system memory as device local, so they
            // would win the memory comparison below against real hardware.
            const bool left_is_cpu = left_prop.deviceType == vk::PhysicalDeviceType::eCpu;
            const bool right_is_cpu = right_prop.deviceType == vk::PhysicalDeviceType::eCpu;
            if (left_is_cpu != right_is_cpu) {
                return right_is_cpu;
            }

            constexpr auto get_mem = [](const vk::PhysicalDeviceMemoryProperties& mem) -> size_t {
                size_t max = 0;
                for (u32 i = 0; i < mem.memoryHeapCount; i++) {
                    const vk::MemoryHeap& heap = mem.memoryHeaps[i];
                    if (heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal && heap.size > max) {
                        max = heap.size;
                    }
                }
                return max;
            };
            size_t left_mem_size = get_mem(std::get<2>(left));
            size_t right_mem_size = get_mem(std::get<2>(right));
            return left_mem_size > right_mem_size;
        });
        physical_device = physical_devices[std::get<0>(properties2[0])];
    } else {
        ASSERT_MSG(physical_device_index < num_physical_devices,
                   "Invalid physical device index {} provided when only {} devices exist",
                   physical_device_index, num_physical_devices);

        physical_device = physical_devices[physical_device_index];
    }

#if defined(__ANDROID__)
    if (xr_runtime) physical_device = xr_runtime->PhysicalDevice(*instance);
#endif
    available_extensions = GetSupportedExtensions(physical_device);
    for (const auto& name : DisabledDeviceExtensions()) {
        if (std::erase(available_extensions, name) != 0) {
            LOG_WARNING(Render_Vulkan, "Extension {} disabled by SHADPS4_VK_DISABLE_EXTENSIONS",
                        name);
        }
    }
    format_properties = GetFormatProperties(physical_device);
    properties = physical_device.getProperties();
    memory_properties = physical_device.getMemoryProperties();
    for (u32 i = 0; i < memory_properties.memoryTypeCount; ++i) {
        LOG_INFO(Render_Vulkan, "Memory type {}: heap {} {}", i,
                 memory_properties.memoryTypes[i].heapIndex,
                 vk::to_string(memory_properties.memoryTypes[i].propertyFlags));
    }
    {
        // Largest sample count every framebuffer attachment kind accepts (see HostSamples).
        const auto counts = u32(properties.limits.framebufferColorSampleCounts &
                                properties.limits.framebufferDepthSampleCounts &
                                properties.limits.framebufferStencilSampleCounts);
        const char* env = std::getenv("SHADPS4_MSAA_PER_FORMAT");
        bool per_format = env && std::string_view(env) == "1";
#ifdef __ANDROID__
        char prop[PROP_VALUE_MAX]{};
        __system_property_get("debug.shadps4.msaa_per_format", prop);
        per_format |= std::string_view(prop) == "1";
#endif
        if (!per_format) {
            if (counts != 0)
                max_host_samples = 1u << (std::bit_width(counts) - 1);
#ifdef __ANDROID__
            // Mobile GPUs that advertise 8x still cannot afford it for PS4 render targets.
            max_host_samples = std::min(max_host_samples, 4u);
#endif
            if (const u32 player = EmulatorSettings.GetMsaaMaxSamples(); player != 0)
                max_host_samples = std::min(max_host_samples, player);
        }
        LOG_INFO(Render_Vulkan, "MSAA: framebuffer sample counts {:#x}, host samples at most {}{}{}",
                 counts, max_host_samples, per_format ? " (per-format override)" : "",
                 force_disable_msaa ? " (MSAA off)" : "");
    }
    CollectDeviceParameters();
    ASSERT_MSG(properties.apiVersion >= TargetVulkanApiVersion,
               "Vulkan {}.{} is required, but only {}.{} is supported by device!",
               VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion),
               VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion));

    CollectToolingInfo();
    if (!CreateDevice())
        throw std::runtime_error("Vulkan logical device creation failed");
    CollectPhysicalMemoryInfo();
    CollectImageFormatInfo();
#ifdef __ANDROID__
    char async_mode[PROP_VALUE_MAX]{};
    __system_property_get("debug.shadps4.async_submit", async_mode);
    if (std::string_view(async_mode) != "0") {
        submissions = std::make_unique<SubmissionWorker>(16, [] {
            Common::SetCurrentThreadName("shadPS4:VkSubmit");
            Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
        });
    }
    LOG_INFO(Render_Vulkan, "Vulkan submission worker: {} (capacity=16, GPU budget=8/scheduler)",
             submissions ? "enabled" : "synchronous diagnostic override");
#endif
}

Instance::~Instance() {
    LOG_INFO(Render_Vulkan, "Instance teardown: device {}", static_cast<bool>(device));
#if defined(__ANDROID__)
    if (xr_runtime) xr_runtime->Stop();
#endif
    // Scheduler owners have drained before allocator, GUI and driver teardown.
    submissions.reset();
    if (device)
        ImGui::Core::Shutdown(GetDevice());
    if (allocator) {
        // Allocations still alive here are never freed: the session's KGSL file stays open for
        // the next one (Android), so the driver cannot reclaim them.
        std::ostringstream live;
        VideoCore::VmaDiagnostics::Append(allocator, physical_device.getMemoryProperties(), false,
                                          live);
        LOG_INFO(Render_Vulkan, "Instance teardown, allocations still alive: {}", live.str());
        vmaDestroyAllocator(allocator);
        VideoCore::VmaDiagnostics::End(allocator);
    }
    if (gpu_reshape.IsActive()) {
        // Children have drained before Instance destruction. Keep the downstream
        // resolver/driver live while the SDK retires its collector and objects.
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr = downstream_device_proc;
        VULKAN_HPP_DEFAULT_DISPATCHER.init(*device);
        gpu_reshape.Shutdown();
        gpu_reshape.PublishStatus(true);
    }
}

std::string Instance::GetDriverVersionName() {
    // Extracted from
    // https://github.com/SaschaWillems/vulkan.gpuinfo.org/blob/5dddea46ea1120b0df14eef8f15ff8e318e35462/functions.php#L308-L314
    const u32 version = properties.driverVersion;
    if (driver_id == vk::DriverId::eNvidiaProprietary) {
        const u32 major = (version >> 22) & 0x3ff;
        const u32 minor = (version >> 14) & 0x0ff;
        const u32 secondary = (version >> 6) & 0x0ff;
        const u32 tertiary = version & 0x003f;
        return fmt::format("{}.{}.{}.{}", major, minor, secondary, tertiary);
    }
    if (driver_id == vk::DriverId::eIntelProprietaryWindows) {
        const u32 major = version >> 14;
        const u32 minor = version & 0x3fff;
        return fmt::format("{}.{}", major, minor);
    }
    return GetReadableVersion(version);
}

bool Instance::CreateDevice() {
    const vk::StructureChain feature_chain =
        physical_device
            .getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan11Features,
                          vk::PhysicalDeviceVulkan12Features, vk::PhysicalDeviceVulkan13Features,
                          vk::PhysicalDeviceRobustness2FeaturesEXT,
                          vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT,
                          vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT,
                          vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT,
                          vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR,
                          vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT,
                          vk::PhysicalDeviceFragmentDensityMapFeaturesEXT,
                          vk::PhysicalDeviceFragmentShadingRateFeaturesKHR,
                          vk::PhysicalDeviceShaderClockFeaturesKHR>();
    features = feature_chain.get().features;
    LOG_INFO(Render_Vulkan, "Shader Int64 path: {}",
             features.shaderInt64 ? "driver SPIR-V Int64 (not a native hardware claim)"
                                  : "host u32 pair lowering (including BDA)");

    const vk::StructureChain properties_chain = physical_device.getProperties2<
        vk::PhysicalDeviceProperties2, vk::PhysicalDeviceVulkan11Properties,
        vk::PhysicalDeviceVulkan12Properties, vk::PhysicalDeviceVulkan13Properties,
        vk::PhysicalDevicePushDescriptorPropertiesKHR,
        vk::PhysicalDeviceFragmentShadingRatePropertiesKHR>();
    vk11_props = properties_chain.get<vk::PhysicalDeviceVulkan11Properties>();
    vk12_props = properties_chain.get<vk::PhysicalDeviceVulkan12Properties>();
    vk13_props = properties_chain.get<vk::PhysicalDeviceVulkan13Properties>();
    push_descriptor_props = properties_chain.get<vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    fragment_shading_rate_properties =
        properties_chain.get<vk::PhysicalDeviceFragmentShadingRatePropertiesKHR>();
    LOG_INFO(Render_Vulkan, "Physical device subgroup size {}", vk11_props.subgroupSize);

    if (available_extensions.empty()) {
        LOG_CRITICAL(Render_Vulkan, "No extensions supported by device.");
        return false;
    }

    fdm_capabilities = spatial::foveation::vulkan::ProbeCapabilities(
        physical_device, VULKAN_HPP_DEFAULT_DISPATCHER);
    fdm_enabled = HostPasses::GetSpatialOptions().foveation != spatial::foveation::Mode::Off &&
                  fdm_capabilities.UsableOnExternalTargets();
    LOG_INFO(Render_Vulkan, "XR presentation FDM enabled={}", fdm_enabled);
    LOG_INFO(Render_Vulkan,
             "FDM: extension={} map={} dynamic={} non_subsampled={} texel={}..{}",
             fdm_capabilities.extension_available, fdm_capabilities.fragment_density_map,
             fdm_capabilities.fragment_density_map_dynamic,
             fdm_capabilities.non_subsampled_images, fdm_capabilities.MinTexel(),
             fdm_capabilities.MaxTexel());

    fragment_shading_rate_features =
        feature_chain.get<vk::PhysicalDeviceFragmentShadingRateFeaturesKHR>();
    fragment_shading_rate_enabled = !fdm_enabled && std::ranges::any_of(
        available_extensions, [](const std::string& name) {
            return name == VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME;
        });
    LOG_INFO(Render_Vulkan,
             "Fragment shading rate: extension={} pipeline={} primitive={} attachment={} "
             "maxFragmentSize={}x{} depthStencilWrites={}",
             fragment_shading_rate_enabled,
             fragment_shading_rate_features.pipelineFragmentShadingRate,
             fragment_shading_rate_features.primitiveFragmentShadingRate,
             fragment_shading_rate_features.attachmentFragmentShadingRate,
             fragment_shading_rate_properties.maxFragmentSize.width,
             fragment_shading_rate_properties.maxFragmentSize.height,
             fragment_shading_rate_properties.fragmentShadingRateWithShaderDepthStencilWrites);
    if (fragment_shading_rate_enabled &&
        fragment_shading_rate_features.pipelineFragmentShadingRate) {
        u32 rate_count = 0;
        if (physical_device.getFragmentShadingRatesKHR(&rate_count, nullptr) == vk::Result::eSuccess &&
            rate_count != 0) {
            std::vector<vk::PhysicalDeviceFragmentShadingRateKHR> rates(rate_count);
            if (physical_device.getFragmentShadingRatesKHR(&rate_count, rates.data()) ==
                vk::Result::eSuccess) {
                for (const auto& rate : rates) {
                    LOG_INFO(Render_Vulkan, "Fragment shading rate option={}x{} samples={:#x}",
                             rate.fragmentSize.width, rate.fragmentSize.height,
                             static_cast<u32>(rate.sampleCounts));
                    if (rate.fragmentSize == vk::Extent2D{2, 1}) {
                        fragment_shading_rates.half_samples |= rate.sampleCounts;
                    }
                    if (rate.fragmentSize == vk::Extent2D{2, 2}) {
                        fragment_shading_rates.quarter_samples |= rate.sampleCounts;
                    }
                }
            }
        }
    }

    boost::container::static_vector<const char*, 32> enabled_extensions;
    const auto add_extension = [&](std::string_view extension) -> bool {
        const auto result =
            std::find_if(available_extensions.begin(), available_extensions.end(),
                         [&](const std::string& name) { return name == extension; });

        if (result != available_extensions.end()) {
            LOG_INFO(Render_Vulkan, "Enabling extension: {}", extension);
            enabled_extensions.push_back(extension.data());
            return true;
        }

        LOG_WARNING(Render_Vulkan, "Extension {} unavailable.", extension);
        return false;
    };

    for (const char* extension :
         {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
          VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME}) {
        if (!add_extension(extension))
            throw std::runtime_error(std::string("Required Vulkan extension unavailable: ") +
                                     extension);
    }

    // Robustness2 makes out-of-bounds accesses well-defined instead of
    // undefined. Native drivers expose all of it, but a portability driver
    // layered over another API may not -- MoltenVK, for one, has
    // robustImageAccess2 only. Enable whatever the device reports and warn
    // about the rest: a guest shader reading past a buffer then gets whatever
    // Metal does rather than a guaranteed zero, which is a correctness risk
    // for that shader but not a reason to refuse to run at all.
    const auto robustness2_features = feature_chain.get<vk::PhysicalDeviceRobustness2FeaturesEXT>();
    robust_buffer_access2 = robustness2_features.robustBufferAccess2;
    robust_image_access2 = robustness2_features.robustImageAccess2;
    null_descriptor = robustness2_features.nullDescriptor;
    if (!robust_buffer_access2 || !robust_image_access2 || !null_descriptor) {
        LOG_WARNING(Render_Vulkan,
                    "Driver has partial robustness2 support (robustBufferAccess2={}, "
                    "robustImageAccess2={}, nullDescriptor={}). Out-of-bounds guest accesses "
                    "may not be well-defined.",
                    robust_buffer_access2, robust_image_access2, null_descriptor);
    }

    // Optional
    maintenance_5 = add_extension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    maintenance_8 = add_extension(VK_KHR_MAINTENANCE_8_EXTENSION_NAME);
    attachment_feedback_loop = add_extension(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
    if (attachment_feedback_loop) {
        attachment_feedback_loop =
            add_extension(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
        if (!attachment_feedback_loop) {
            // We want both extensions so remove the first if the second isn't available
            enabled_extensions.pop_back();
        }
    }
    depth_range_unrestricted = add_extension(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
    dynamic_state_3 = add_extension(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    if (dynamic_state_3) {
        dynamic_state_3_features =
            feature_chain.get<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- extendedDynamicState3ColorWriteMask: {}",
                 dynamic_state_3_features.extendedDynamicState3ColorWriteMask);
    }
    custom_border_color = add_extension(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    depth_clip_control = add_extension(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
    depth_clip_enable = add_extension(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
    vertex_input_dynamic_state = add_extension(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    // Games excessively leave restart enabled with lists when it isn't actually needed, and it
    // slows down KosmicKrisp due to unrolling. Revisit if KosmicKrisp moves this to mesh shaders.
    list_restart = driver_id != vk::DriverId::eMesaKosmickrisp &&
                   add_extension(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME);
    if (list_restart) {
        list_restart_features =
            feature_chain.get<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- primitiveTopologyListRestart: {}",
                 list_restart_features.primitiveTopologyListRestart);
        LOG_INFO(Render_Vulkan, "- primitiveTopologyPatchListRestart: {}",
                 list_restart_features.primitiveTopologyPatchListRestart);
    }
    amd_shader_explicit_vertex_parameter =
        add_extension(VK_AMD_SHADER_EXPLICIT_VERTEX_PARAMETER_EXTENSION_NAME);
    if (!amd_shader_explicit_vertex_parameter) {
        fragment_shader_barycentric =
            add_extension(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
    }
    provoking_vertex = add_extension(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
    shader_stencil_export = add_extension(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    image_load_store_lod = add_extension(VK_AMD_SHADER_IMAGE_LOAD_STORE_LOD_EXTENSION_NAME);
    amd_gcn_shader = add_extension(VK_AMD_GCN_SHADER_EXTENSION_NAME);
    amd_shader_trinary_minmax = add_extension(VK_AMD_SHADER_TRINARY_MINMAX_EXTENSION_NAME);
    nv_framebuffer_mixed_samples = add_extension(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
    amd_mixed_attachment_samples = add_extension(VK_AMD_MIXED_ATTACHMENT_SAMPLES_EXTENSION_NAME);
    shader_atomic_float = add_extension(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME);
    shader_atomic_float2 = add_extension(VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME);
    if (shader_atomic_float2) {
        shader_atomic_float2_features =
            feature_chain.get<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- shaderBufferFloat32AtomicMinMax: {}",
                 shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax);
        LOG_INFO(Render_Vulkan, "- shaderImageFloat32AtomicMinMax: {}",
                 shader_atomic_float2_features.shaderImageFloat32AtomicMinMax);
    }
    workgroup_memory_explicit_layout =
        add_extension(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
    if (workgroup_memory_explicit_layout) {
        workgroup_memory_explicit_layout_features =
            feature_chain.get<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- workgroupMemoryExplicitLayout: {}",
                 workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout);
        LOG_INFO(Render_Vulkan, "- workgroupMemoryExplicitLayoutScalarBlockLayout: {}",
                 workgroup_memory_explicit_layout_features
                     .workgroupMemoryExplicitLayoutScalarBlockLayout);
        LOG_INFO(
            Render_Vulkan, "- workgroupMemoryExplicitLayout16BitAccess: {}",
            workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess);
    }
    image_2d_view_of_3d = add_extension(VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME);
    if (image_2d_view_of_3d) {
        image_2d_view_of_3d_features =
            feature_chain.get<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- image2DViewOf3D: {}",
                 image_2d_view_of_3d_features.image2DViewOf3D);
        LOG_INFO(Render_Vulkan, "- sampler2DViewOf3D: {}",
                 image_2d_view_of_3d_features.sampler2DViewOf3D);
    }
    image_view_min_lod = add_extension(VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME);
    if (fragment_shading_rate_enabled) {
        fragment_shading_rate_enabled =
            add_extension(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME) &&
            fragment_shading_rate_features.pipelineFragmentShadingRate;
    }
    if (fdm_enabled) {
        if (!add_extension(VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME)) {
            fdm_enabled = false;
        }
    }
    supports_memory_budget = add_extension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    shader_clock = add_extension(VK_KHR_SHADER_CLOCK_EXTENSION_NAME);
    if (shader_clock) {
        shader_clock_features = feature_chain.get<vk::PhysicalDeviceShaderClockFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- shaderSubgroupClock: {}",
                 shader_clock_features.shaderSubgroupClock);
    }
    const bool calibrated_timestamps =
#if defined(SHADPS4_PROFILER_RING)
        add_extension(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
#else
        TRACY_GPU_ENABLED ? add_extension(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) : false;
#endif
    calibrated_timestamps_enabled = calibrated_timestamps;

    const auto family_properties = physical_device.getQueueFamilyProperties();
    if (family_properties.empty()) {
        LOG_CRITICAL(Render_Vulkan, "Physical device reported no queues.");
        return false;
    }

    bool graphics_queue_found = false;
    for (std::size_t i = 0; i < family_properties.size(); i++) {
        const u32 index = static_cast<u32>(i);
        if (family_properties[i].queueFlags & vk::QueueFlagBits::eGraphics) {
            queue_family_index = index;
            graphics_queue_found = true;
        }
    }

    if (!graphics_queue_found) {
        LOG_CRITICAL(Render_Vulkan, "Unable to find graphics and/or present queues.");
        return false;
    }

    // A discrete GPU reads host memory across PCIe. Its copy-only (DMA) family moves the small
    // per-draw data the CPU writes into VRAM alongside the graphics queue.
    std::optional<u32> transfer_family;
    if (IsDiscrete()) {
        for (std::size_t i = 0; i < family_properties.size(); i++) {
            const auto flags = family_properties[i].queueFlags;
            if ((flags & vk::QueueFlagBits::eTransfer) &&
                !(flags & (vk::QueueFlagBits::eGraphics | vk::QueueFlagBits::eCompute)) &&
                family_properties[i].queueCount > 0) {
                transfer_family = static_cast<u32>(i);
                break;
            }
        }
    }

    static constexpr std::array queue_priorities = {1.0f};
    std::array<vk::DeviceQueueCreateInfo, 2> queue_infos{
        vk::DeviceQueueCreateInfo{
            .queueFamilyIndex = queue_family_index,
            .queueCount = static_cast<u32>(queue_priorities.size()),
            .pQueuePriorities = queue_priorities.data(),
        },
        vk::DeviceQueueCreateInfo{
            .queueFamilyIndex = transfer_family.value_or(0),
            .queueCount = 1,
            .pQueuePriorities = queue_priorities.data(),
        },
    };

    const auto vk11_features = feature_chain.get<vk::PhysicalDeviceVulkan11Features>();
    vk12_features = feature_chain.get<vk::PhysicalDeviceVulkan12Features>();
    vk13_features = feature_chain.get<vk::PhysicalDeviceVulkan13Features>();
    vk::StructureChain device_chain = {
        vk::DeviceCreateInfo{
            .queueCreateInfoCount = transfer_family ? 2u : 1u,
            .pQueueCreateInfos = queue_infos.data(),
            .enabledExtensionCount = static_cast<u32>(enabled_extensions.size()),
            .ppEnabledExtensionNames = enabled_extensions.data(),
        },
        vk::PhysicalDeviceFeatures2{
            .features{
                .robustBufferAccess = features.robustBufferAccess,
                .imageCubeArray = features.imageCubeArray,
                .independentBlend = features.independentBlend,
                .geometryShader = features.geometryShader,
                .tessellationShader = features.tessellationShader,
                .sampleRateShading = features.sampleRateShading,
                .dualSrcBlend = features.dualSrcBlend,
                .logicOp = features.logicOp,
                .multiDrawIndirect = features.multiDrawIndirect,
                .depthClamp = features.depthClamp,
                .depthBiasClamp = features.depthBiasClamp,
                .fillModeNonSolid = features.fillModeNonSolid,
                .depthBounds = features.depthBounds,
                .wideLines = features.wideLines,
                .multiViewport = features.multiViewport,
                .samplerAnisotropy = features.samplerAnisotropy,
                .textureCompressionASTC_LDR = features.textureCompressionASTC_LDR,
                .textureCompressionBC = features.textureCompressionBC,
                .vertexPipelineStoresAndAtomics = features.vertexPipelineStoresAndAtomics,
                .fragmentStoresAndAtomics = features.fragmentStoresAndAtomics,
                .shaderImageGatherExtended = features.shaderImageGatherExtended,
                .shaderStorageImageExtendedFormats = features.shaderStorageImageExtendedFormats,
                .shaderStorageImageMultisample = features.shaderStorageImageMultisample,
                .shaderClipDistance = features.shaderClipDistance,
                .shaderFloat64 = features.shaderFloat64,
                .shaderInt64 = features.shaderInt64,
                .shaderInt16 = features.shaderInt16,
                .sparseBinding = features.sparseBinding,
                .sparseResidencyBuffer = features.sparseResidencyBuffer,
                .sparseResidencyAliased = UseSparseBackingAddresses(),
            },
        },
        vk::PhysicalDeviceVulkan11Features{
            .storageBuffer16BitAccess = vk11_features.storageBuffer16BitAccess,
            .shaderDrawParameters = vk11_features.shaderDrawParameters,
        },
        vk::PhysicalDeviceVulkan12Features{
            .samplerMirrorClampToEdge = vk12_features.samplerMirrorClampToEdge,
            .drawIndirectCount = vk12_features.drawIndirectCount,
            .storageBuffer8BitAccess = vk12_features.storageBuffer8BitAccess,
            .shaderBufferInt64Atomics = vk12_features.shaderBufferInt64Atomics,
            .shaderSharedInt64Atomics = vk12_features.shaderSharedInt64Atomics,
            .shaderFloat16 = vk12_features.shaderFloat16,
            .shaderInt8 = vk12_features.shaderInt8,
            .scalarBlockLayout = vk12_features.scalarBlockLayout,
            .uniformBufferStandardLayout = vk12_features.uniformBufferStandardLayout,
            .separateDepthStencilLayouts = vk12_features.separateDepthStencilLayouts,
            .hostQueryReset = vk12_features.hostQueryReset,
            .timelineSemaphore = vk12_features.timelineSemaphore,
            .bufferDeviceAddress = vk12_features.bufferDeviceAddress,
            .shaderOutputLayer = vk12_features.shaderOutputLayer,
            .shaderOutputViewportIndex = vk12_features.shaderOutputViewportIndex,
        },
        vk::PhysicalDeviceVulkan13Features{
            .robustImageAccess = vk13_features.robustImageAccess,
            .shaderDemoteToHelperInvocation = vk13_features.shaderDemoteToHelperInvocation,
            .subgroupSizeControl = vk13_features.subgroupSizeControl,
            .synchronization2 = vk13_features.synchronization2,
            .dynamicRendering = vk13_features.dynamicRendering,
            .maintenance4 = vk13_features.maintenance4,
        },
        // Extensions
        vk::PhysicalDeviceCustomBorderColorFeaturesEXT{
            .customBorderColors = true,
            .customBorderColorWithoutFormat = true,
        },
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT{
            .extendedDynamicState3ColorWriteMask =
                dynamic_state_3_features.extendedDynamicState3ColorWriteMask,
        },
        vk::PhysicalDeviceDepthClipControlFeaturesEXT{
            .depthClipControl = true,
        },
        vk::PhysicalDeviceDepthClipEnableFeaturesEXT{
            .depthClipEnable = true,
        },
        vk::PhysicalDeviceRobustness2FeaturesEXT{
            .robustBufferAccess2 = robust_buffer_access2,
            .robustImageAccess2 = robust_image_access2,
            .nullDescriptor = null_descriptor,
        },
        vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT{
            .vertexInputDynamicState = true,
        },
        vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT{
            .primitiveTopologyListRestart = list_restart_features.primitiveTopologyListRestart,
            .primitiveTopologyPatchListRestart =
                list_restart_features.primitiveTopologyPatchListRestart,
        },
        vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR{
            .fragmentShaderBarycentric = true,
        },
        vk::PhysicalDeviceProvokingVertexFeaturesEXT{
            .provokingVertexLast = true,
        },
        vk::PhysicalDeviceVertexAttributeDivisorFeatures{
            .vertexAttributeInstanceRateDivisor = true,
        },
        vk::PhysicalDeviceMaintenance5FeaturesKHR{
            .maintenance5 = true,
        },
        vk::PhysicalDeviceMaintenance8FeaturesKHR{
            .maintenance8 = true,
        },
        vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT{
            .attachmentFeedbackLoopLayout = true,
        },
        vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT{
            .attachmentFeedbackLoopDynamicState = true,
        },
        vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT{
            .shaderBufferFloat32AtomicMinMax =
                shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax,
            .shaderImageFloat32AtomicMinMax =
                shader_atomic_float2_features.shaderImageFloat32AtomicMinMax,
        },
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR{
            .workgroupMemoryExplicitLayout =
                workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout,
            .workgroupMemoryExplicitLayoutScalarBlockLayout =
                workgroup_memory_explicit_layout_features
                    .workgroupMemoryExplicitLayoutScalarBlockLayout,
            .workgroupMemoryExplicitLayout16BitAccess =
                workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess,
        },
        vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT{
            .image2DViewOf3D = image_2d_view_of_3d_features.image2DViewOf3D,
            .sampler2DViewOf3D = image_2d_view_of_3d_features.sampler2DViewOf3D,
        },
        vk::PhysicalDeviceImageViewMinLodFeaturesEXT{
            .minLod = true,
        },
        vk::PhysicalDeviceFragmentDensityMapFeaturesEXT{
            .fragmentDensityMap = fdm_enabled ? VK_TRUE : VK_FALSE,
            .fragmentDensityMapDynamic =
                fdm_enabled && fdm_capabilities.fragment_density_map_dynamic ? VK_TRUE : VK_FALSE,
            .fragmentDensityMapNonSubsampledImages =
                fdm_enabled && fdm_capabilities.non_subsampled_images ? VK_TRUE : VK_FALSE,
        },
        vk::PhysicalDeviceFragmentShadingRateFeaturesKHR{
            .pipelineFragmentShadingRate =
                fragment_shading_rate_enabled &&
                    fragment_shading_rate_features.pipelineFragmentShadingRate,
            .primitiveFragmentShadingRate = VK_FALSE,
            .attachmentFragmentShadingRate = VK_FALSE,
        },
        vk::PhysicalDeviceShaderClockFeaturesKHR{
            .shaderSubgroupClock = shader_clock_features.shaderSubgroupClock,
        },
    };

    if (!custom_border_color) {
        device_chain.unlink<vk::PhysicalDeviceCustomBorderColorFeaturesEXT>();
    }
    if (!dynamic_state_3) {
        device_chain.unlink<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
    }
    if (!depth_clip_control) {
        device_chain.unlink<vk::PhysicalDeviceDepthClipControlFeaturesEXT>();
    }
    if (!depth_clip_enable) {
        device_chain.unlink<vk::PhysicalDeviceDepthClipEnableFeaturesEXT>();
    }
    if (!vertex_input_dynamic_state) {
        device_chain.unlink<vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT>();
    }
    if (!list_restart) {
        device_chain.unlink<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
    }
    if (!fragment_shader_barycentric) {
        device_chain.unlink<vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR>();
    }
    if (!provoking_vertex) {
        device_chain.unlink<vk::PhysicalDeviceProvokingVertexFeaturesEXT>();
    }
    if (!maintenance_5) {
        device_chain.unlink<vk::PhysicalDeviceMaintenance5FeaturesKHR>();
    }
    if (!maintenance_8) {
        device_chain.unlink<vk::PhysicalDeviceMaintenance8FeaturesKHR>();
    }
    if (!attachment_feedback_loop) {
        device_chain.unlink<vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT>();
        device_chain.unlink<vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT>();
    }
    if (!shader_atomic_float2) {
        device_chain.unlink<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
    }
    if (!workgroup_memory_explicit_layout) {
        device_chain.unlink<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
    }
    if (!image_2d_view_of_3d) {
        device_chain.unlink<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
    }
    if (!image_view_min_lod) {
        device_chain.unlink<vk::PhysicalDeviceImageViewMinLodFeaturesEXT>();
    }
    if (!fdm_enabled) {
        device_chain.unlink<vk::PhysicalDeviceFragmentDensityMapFeaturesEXT>();
    }
    if (!fragment_shading_rate_enabled) {
        device_chain.unlink<vk::PhysicalDeviceFragmentShadingRateFeaturesKHR>();
    }
    if (!shader_clock) {
        device_chain.unlink<vk::PhysicalDeviceShaderClockFeaturesKHR>();
    }

    gpu_reshape.ConfigureDeviceFeatures(
        static_cast<const VkPhysicalDeviceFeatures&>(features),
        static_cast<VkPhysicalDeviceFeatures&>(device_chain.get<vk::PhysicalDeviceFeatures2>().features),
        static_cast<const VkPhysicalDeviceVulkan12Features&>(vk12_features),
        static_cast<VkPhysicalDeviceVulkan12Features&>(device_chain.get<vk::PhysicalDeviceVulkan12Features>()));
    auto [device_result, dev] = [&]() -> vk::ResultValue<vk::UniqueDevice> {
#if defined(__ANDROID__)
        if (xr_runtime) {
            const auto raw = xr_runtime->CreateDevice(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
                physical_device, static_cast<const VkDeviceCreateInfo&>(device_chain.get()));
            VULKAN_HPP_DEFAULT_DISPATCHER.init(vk::Device(raw));
            return {vk::Result::eSuccess, vk::UniqueDevice(vk::Device(raw), {nullptr, VULKAN_HPP_DEFAULT_DISPATCHER})};
        }
#endif
        return physical_device.createDeviceUnique(device_chain.get());
    }();
    if (device_result != vk::Result::eSuccess) {
        LOG_CRITICAL(Render_Vulkan, "Failed to create device: {}", vk::to_string(device_result));
        return false;
    }
    device = std::move(dev);

    VULKAN_HPP_DEFAULT_DISPATCHER.init(*device);

    downstream_device_proc = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    gpu_reshape.SetIdentity(diagnostics ? diagnostics->Generation() : 0,
        driver ? driver->identity : std::string{properties.deviceName.data()});
    gpu_reshape.Initialize(*instance, physical_device, *device,
        std::min(TargetVulkanApiVersion, properties.apiVersion),
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr, downstream_device_proc);
    if (gpu_reshape.IsActive()) {
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr = gpu_reshape.GetHookedDeviceProcAddr();
        VULKAN_HPP_DEFAULT_DISPATCHER.init(*device);
    }
    gpu_reshape.PublishStatus(true);
    LOG_INFO(Render_Vulkan, "GPU Reshape: {} maxPushConstantsSize={}",
        gpu_reshape.StatusText(), properties.limits.maxPushConstantsSize);

    graphics_queue = device->getQueue(queue_family_index, 0);
    present_queue = device->getQueue(queue_family_index, 0);
    if (transfer_family) {
        transfer_queue = device->getQueue(*transfer_family, 0);
        transfer_queue_family_index = transfer_family;
        LOG_INFO(Render_Vulkan, "Dedicated transfer queue family {}", *transfer_family);
    }

    if (TRACY_GPU_ENABLED && calibrated_timestamps) {
        const auto [time_domains_result, time_domains] =
            physical_device.getCalibrateableTimeDomainsEXT();
        if (time_domains_result == vk::Result::eSuccess) {
#if _WIN64
            const bool has_host_time_domain =
                std::find(time_domains.cbegin(), time_domains.cend(),
                          vk::TimeDomainEXT::eQueryPerformanceCounter) != time_domains.cend();
#elif __linux__
            const bool has_host_time_domain =
                std::find(time_domains.cbegin(), time_domains.cend(),
                          vk::TimeDomainEXT::eClockMonotonicRaw) != time_domains.cend();
#else
            // Tracy limitation means only Windows and Linux can use host time domain.
            // https://github.com/shadps4-emu/tracy/blob/c6d779d78508514102fbe1b8eb28bda10d95bb2a/public/tracy/TracyVulkan.hpp#L384-L389
            const bool has_host_time_domain = false;
#endif
            if (has_host_time_domain) {
                static constexpr std::string_view context_name{"vk_rasterizer"};
                profiler_context = TracyVkContextHostCalibrated(
                    *instance, physical_device, *device,
                    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
                    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr);
                TracyVkContextName(profiler_context, context_name.data(), context_name.size());
            }
        } else {
            LOG_WARNING(Render_Vulkan, "Could not query calibrated time domains for profiling: {}",
                        vk::to_string(time_domains_result));
        }
    }

    CreateAllocator();
    return true;
}

void Instance::CreateAllocator() {
    const VmaVulkanFunctions functions = {
        .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
        .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr,
    };

    const VmaAllocatorCreateInfo allocator_info = {
        .flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT |
                 (supports_memory_budget ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT : 0u),
        .physicalDevice = physical_device,
        .device = *device,
        .pVulkanFunctions = &functions,
        .instance = *instance,
        .vulkanApiVersion = TargetVulkanApiVersion,
    };

    const VkResult result = VideoCore::VmaDiagnostics::CreateAllocator(
        allocator_info, MemoryPolicy(), &allocator);
    if (result != VK_SUCCESS) {
        UNREACHABLE_MSG("Failed to initialize VMA with error {}",
                        vk::to_string(vk::Result{result}));
    }
}

std::string Instance::DeviceSummary() const {
    const auto it = std::ranges::find(physical_devices, physical_device);
    const auto index = static_cast<std::size_t>(std::distance(physical_devices.begin(), it));
    return fmt::format("{} ({}, {} of {})", GetModelName(), DeviceTypeName(properties.deviceType),
                       index + 1, physical_devices.size());
}

void Instance::CollectDeviceParameters() {
    const vk::StructureChain property_chain =
        physical_device
            .getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceDriverProperties>();
    const vk::PhysicalDeviceDriverProperties driver =
        property_chain.get<vk::PhysicalDeviceDriverProperties>();

    driver_id = driver.driverID;
    vendor_name = driver.driverName.data();

    const std::string model_name{GetModelName()};
    const std::string driver_version = GetDriverVersionName();
    const std::string driver_name = fmt::format("{} {}", vendor_name, driver_version);
    const std::string api_version = GetReadableVersion(properties.apiVersion);
    const std::string extensions = fmt::format("{}", fmt::join(available_extensions, ", "));

    LOG_INFO(Render_Vulkan, "GPU_Vendor: {}", vendor_name);
    LOG_INFO(Render_Vulkan, "GPU_Model: {}", model_name);
    LOG_INFO(Render_Vulkan, "GPU_Integrated: {}", IsIntegrated() ? "Yes" : "No");
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Driver: {}", driver_name);
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Version: {}", api_version);
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Extensions: {}", extensions);
}

void Instance::CollectPhysicalMemoryInfo() {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = supports_memory_budget ? &budget : nullptr,
    };
    physical_device.getMemoryProperties2(&props);
    const auto& memory_props = props.memoryProperties;
    const size_t num_props = memory_props.memoryHeapCount;
    total_memory_budget = 0;
    u64 device_initial_usage = 0;
    u64 local_memory = 0;
    for (size_t i = 0; i < num_props; ++i) {
        const bool is_device_local =
            (memory_props.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) !=
            vk::MemoryHeapFlags{};
        if (!IsIntegrated() && !is_device_local) {
            // Ignore non-device local memory on discrete GPUs.
            continue;
        }
        valid_heaps.push_back(i);
        if (is_device_local) {
            local_memory += memory_props.memoryHeaps[i].size;
        }
        if (supports_memory_budget) {
            device_initial_usage += budget.heapUsage[i];
            total_memory_budget += budget.heapBudget[i];
            continue;
        }
        // If memory budget is not supported, use the size of the heap as the budget.
        total_memory_budget += memory_props.memoryHeaps[i].size;
    }
    if (!IsIntegrated()) {
        // We reserve some memory for the system.
        const u64 system_memory = std::min<u64>(total_memory_budget / 8, 1_GB);
        total_memory_budget -= system_memory;
        return;
    }
    // Leave at least 8 GB for the system on integrated GPUs.
    const s64 available_memory = static_cast<s64>(total_memory_budget - device_initial_usage);
#ifdef __ANDROID__
    // Mobile UMA: the device-local heap already is the driver's share of RAM and there are no
    // 8 GB to leave; keep the heap as the texture GC budget (about 11 GiB on Swan and Thor).
    total_memory_budget =
        static_cast<u64>(std::max<s64>(available_memory - 8_GB, static_cast<s64>(local_memory)));
#else
    total_memory_budget =
        static_cast<u64>(std::max<s64>(available_memory - 8_GB, static_cast<s64>(2_GB)));
#endif
}

void Instance::CollectImageFormatInfo() {
    // Check for block texel view support using basic image format info.
    const vk::PhysicalDeviceImageFormatInfo2 block_texel_view_info{
        .format = vk::Format::eBc1RgbaUnormBlock,
        .type = vk::ImageType::e2D,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled,
        .flags = vk::ImageCreateFlagBits::eBlockTexelViewCompatible,
    };
    const auto block_texel_view_props =
        physical_device.getImageFormatProperties2(block_texel_view_info);
    supports_block_texel_view = block_texel_view_props.result == vk::Result::eSuccess;
    LOG_INFO(Render_Vulkan, "Block Texel View support: {}",
             supports_block_texel_view ? "Yes" : "No");

    // Keep the Vulkan feature bits beside the per-format probe. The latter
    // answers whether the exact image usages are available; these bits are the
    // implementation-wide contract for BC/ASTC compressed sampling.
    const auto device_features = physical_device.getFeatures2();
    LOG_INFO(Render_Vulkan, "Compressed texture features: BC={} ASTC_LDR={}",
             bool(device_features.features.textureCompressionBC),
             bool(device_features.features.textureCompressionASTC_LDR));

    // Keep the mobile compressed-format decision explicit. PS4 texture descriptors
    // arrive as BC1..BC7, while most Android GPUs expose ASTC instead of BC. The
    // texture cache must not silently claim a BC fallback when the device has no
    // sampled-image support for the format.
    constexpr std::array compressed_formats{
        vk::Format::eBc1RgbaUnormBlock, vk::Format::eBc2UnormBlock,
        vk::Format::eBc3UnormBlock,    vk::Format::eBc4UnormBlock,
        vk::Format::eBc5UnormBlock,    vk::Format::eBc6HUfloatBlock,
        vk::Format::eBc7UnormBlock,    vk::Format::eAstc4x4UnormBlock,
        vk::Format::eAstc6x6UnormBlock, vk::Format::eAstc8x8UnormBlock,
    };
    for (const auto format : compressed_formats) {
        // This probe deliberately queries the physical device directly. The
        // normal format cache only contains formats used by the guest surface
        // table, which does not include ASTC.
        const auto features = physical_device.getFormatProperties2(format).formatProperties;
        LOG_INFO(Render_Vulkan, "Compressed format {}: sampled={} transfer_src={} transfer_dst={}",
                 vk::to_string(format),
                 bool(features.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage),
                 bool(features.optimalTilingFeatures & vk::FormatFeatureFlagBits::eTransferSrc),
                 bool(features.optimalTilingFeatures & vk::FormatFeatureFlagBits::eTransferDst));
    }

    // ASTC is a host-only transcode format, absent from the guest format table.
    for (const auto format : {vk::Format::eAstc4x4UnormBlock, vk::Format::eAstc4x4SrgbBlock,
                             vk::Format::eAstc6x6UnormBlock, vk::Format::eAstc6x6SrgbBlock}) {
        vk::FormatProperties3 properties;
        vk::FormatProperties2 query{.pNext = &properties};
        physical_device.getFormatProperties2(format, &query);
        properties.pNext = nullptr;
        format_properties.insert_or_assign(format, properties);
    }

    // Check and log format support details.
    for (const auto& format : LiverpoolToVK::SurfaceFormats()) {
        if (!IsFormatSupported(format.vk_format, format.flags)) {
            LOG_WARNING(Render_Vulkan,
                        "Surface format data_format={}, number_format={} is not fully supported "
                        "(vk_format={}, missing features={})",
                        static_cast<u32>(format.data_format),
                        static_cast<u32>(format.number_format), vk::to_string(format.vk_format),
                        vk::to_string(format.flags & ~GetFormatFeatureFlags(format.vk_format)));
        }
    }
    for (const auto& format : LiverpoolToVK::DepthFormats()) {
        if (!IsFormatSupported(format.vk_format, format.flags)) {
            LOG_WARNING(Render_Vulkan,
                        "Depth format z_format={}, stencil_format={} is not fully supported "
                        "(vk_format={}, missing features={})",
                        static_cast<u32>(format.z_format), static_cast<u32>(format.stencil_format),
                        vk::to_string(format.vk_format),
                        vk::to_string(format.flags & ~GetFormatFeatureFlags(format.vk_format)));
        }
    }
}

bool Instance::UseSparseBackingAddresses() const {
#if defined(__ANDROID__)
    return driver_id == vk::DriverId::eMesaTurnip && features.sparseResidencyAliased &&
           renderdoc_attached;
#else
    return false;
#endif
}

void Instance::CollectToolingInfo() {
    if (driver_id == vk::DriverId::eAmdProprietary ||
        driver_id == vk::DriverId::eIntelProprietaryWindows) {
        // AMD: Causes issues with Reshade.
        // Intel: Causes crash on start.
        return;
    }
    const auto [tools_result, tools] = physical_device.getToolProperties();
    if (tools_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Could not get Vulkan tool properties: {}",
                  vk::to_string(tools_result));
        return;
    }
    for (const vk::PhysicalDeviceToolProperties& tool : tools) {
        const std::string_view name = tool.name;
        renderdoc_attached |= name == "RenderDoc";
        LOG_INFO(Render_Vulkan, "Attached debugging tool: {}", name);
    }
}

u64 Instance::GetDeviceMemoryUsage(u64* budget) const {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT memory_budget_props{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = &memory_budget_props,
    };
    physical_device.getMemoryProperties2(&props);

    u64 total_usage = 0;
    u64 total_budget = 0;
    for (const size_t heap : valid_heaps) {
        total_usage += memory_budget_props.heapUsage[heap];
        total_budget += memory_budget_props.heapBudget[heap];
    }
    if (budget) {
        *budget = total_budget;
    }
    return total_usage;
}

vk::FormatFeatureFlags2 Instance::GetFormatFeatureFlags(vk::Format format) const {
    const auto it = format_properties.find(format);
    if (it == format_properties.end()) {
        UNIMPLEMENTED_MSG("Properties of format {} have not been queried.", vk::to_string(format));
    }

    return it->second.optimalTilingFeatures | it->second.bufferFeatures;
}

bool Instance::IsFormatSupported(const vk::Format format,
                                 const vk::FormatFeatureFlags2 flags) const {
    if (format == vk::Format::eUndefined) [[unlikely]] {
        return true;
    }
    return (GetFormatFeatureFlags(format) & flags) == flags;
}

vk::Format Instance::GetSupportedFormat(const vk::Format format,
                                        const vk::FormatFeatureFlags2 flags) const {
    if (!IsFormatSupported(format, flags)) [[unlikely]] {
        switch (format) {
        case vk::Format::eD16UnormS8Uint:
            if (IsFormatSupported(vk::Format::eD24UnormS8Uint, flags)) {
                return vk::Format::eD24UnormS8Uint;
            }
            if (IsFormatSupported(vk::Format::eD32SfloatS8Uint, flags)) {
                return vk::Format::eD32SfloatS8Uint;
            }
            break;
        case vk::Format::eR8Srgb:
            if (IsFormatSupported(vk::Format::eR8Unorm, flags)) {
                return vk::Format::eR8Unorm;
            }
            break;
        case vk::Format::eR8G8Srgb:
            if (IsFormatSupported(vk::Format::eR8G8Unorm, flags)) {
                return vk::Format::eR8G8Unorm;
            }
            break;
        default:
            break;
        }
    }
    return format;
}

} // namespace Vulkan
