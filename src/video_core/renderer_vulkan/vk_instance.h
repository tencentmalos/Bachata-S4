// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <mutex>
#include <optional>
#include "video_core/texture_cache/scale_policy.h"
#include "video_core/host_memory_policy.h"
#include "common/gpu_timing.h"
#include <span>
#include <unordered_map>

#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_gpu_reshape.h"
#include "video_core/renderer_vulkan/vk_fragment_shading_rate.h"
#include "core/diagnostics/diagnostics_hub_registry.h"
#include "video_core/renderer_vulkan/submission_worker.h"
#include "spatial/foveation/vulkan/FragmentDensityMap.h"

#define TRACY_VK_USE_SYMBOL_TABLE
#include <tracy/TracyVulkan.hpp>

namespace Frontend {
class Window;
}

VK_DEFINE_HANDLE(VmaAllocator)

namespace Vulkan {

class Instance {
public:
    explicit Instance(bool validation = false, bool crash_diagnostic = false,
                      DriverLease driver = {});
    explicit Instance(Frontend::Window& window, s32 physical_device_index,
                      bool enable_validation = false, bool enable_crash_diagnostic = false,
                      DriverLease driver = {});
    ~Instance();

    const auto& ScalePolicy() const { return scale_policy; }
    bool IsMsaaDisabled() const { return force_disable_msaa; }
    /// Host sample count for a guest MSAA target: 1 with MSAA off, else the guest count clamped
    /// to what the device advertises for framebuffer colour and depth/stencil attachments
    /// (Turnip: 4), on Android also to at most 4 (8x is far too slow on mobile GPUs), and to the
    /// player's own limit (Android gpu.msaa 2x). A title that renders 4 colour / 8 depth samples
    /// (PS4 EQAA, ASTRO BOT) then gets one consistent count instead of colour promoted to 8x and
    /// copied between 4x and 8x backings every pass. Only the diagnostic
    /// SHADPS4_MSAA_PER_FORMAT=1 / debug.shadps4.msaa_per_format=1 keeps the per-format counts
    /// (8x where the image format allows it), as before.
    u32 HostSamples(u32 guest_samples) const {
        return force_disable_msaa ? 1u : std::min(guest_samples, max_host_samples);
    }
    u32 MaxHostSamples() const { return max_host_samples; }
    auto MemoryPolicy() const { return VideoCore::HostMemoryPolicy::For(scale_policy); }

    const auto& Diagnostics() const { return diagnostics; }
    u64 DiagnosticGeneration() const { return diagnostics ? diagnostics->Generation() : 0; }

    const auto& GpuTiming() const { return gpu_timing; }
    bool HasCalibratedTimestamps() const { return calibrated_timestamps_enabled; }

    OpenXr::Runtime* Xr() const { return xr_runtime.get(); }
    SubmissionWorker* Submissions() const { return submissions.get(); }
    std::mutex& QueueMutex() const { return queue_mutex; }
    void DrainSubmissions() const { if (submissions) submissions->Drain(); }
    void CheckSubmissionHealth() const { if (submissions) submissions->CheckHealth(); }

    /// Returns a formatted string for the driver version
    std::string GetDriverVersionName();

    /// Gets a compatibility format if the format is not supported.
    [[nodiscard]] vk::Format GetSupportedFormat(vk::Format format,
                                                vk::FormatFeatureFlags2 flags) const;

    /// Returns the Vulkan instance
    vk::Instance GetInstance() const {
        return *instance;
    }

    /// Returns the current physical device
    vk::PhysicalDevice GetPhysicalDevice() const {
        return physical_device;
    }

    /// Returns the Vulkan device
    vk::Device GetDevice() const {
        return *device;
    }

    /// Returns the VMA allocator handle
    VmaAllocator GetAllocator() const {
        return allocator;
    }

    /// Returns a list of the available physical devices
    std::span<const vk::PhysicalDevice> GetPhysicalDevices() const {
        return physical_devices;
    }

    /// Retrieve queue information
    u32 GetGraphicsQueueFamilyIndex() const {
        return queue_family_index;
    }

    u32 GetPresentQueueFamilyIndex() const {
        return queue_family_index;
    }

    vk::Queue GetGraphicsQueue() const {
        return graphics_queue;
    }

    vk::Queue GetPresentQueue() const {
        return present_queue;
    }

    /// Copy-only (DMA) queue of a discrete GPU, used by one owner thread (the buffer cache's
    /// staged stream buffer). Unset on other GPUs.
    std::optional<u32> GetTransferQueueFamilyIndex() const {
        return transfer_queue_family_index;
    }

    vk::Queue GetTransferQueue() const {
        return transfer_queue;
    }

    TracyVkCtx GetProfilerContext() const {
        return profiler_context;
    }

    /// Returns true if anisotropic filtering is supported
    bool IsAnisotropicFilteringSupported() const {
        return features.samplerAnisotropy;
    }

    /// Returns true if depth bounds testing is supported
    bool IsDepthBoundsSupported() const {
        return features.depthBounds;
    }

    /// Returns true if 16-bit floats are supported in shaders
    bool IsShaderFloat16Supported() const {
        return vk12_features.shaderFloat16;
    }

    /// Returns true if 64-bit floats are supported in shaders
    bool IsShaderFloat64Supported() const {
        return features.shaderFloat64;
    }

    /// Returns true if 64-bit ints are supported in shaders
    bool IsShaderInt64Supported() const {
        return features.shaderInt64;
    }

    /// Returns true if 16-bit ints are supported in shaders
    bool IsShaderInt16Supported() const {
        return features.shaderInt16;
    }

    /// Returns true if 8-bit ints are supported in shaders
    bool IsShaderInt8Supported() const {
        return vk12_features.shaderInt8;
    }

    /// Returns true if VK_KHR_maintenance8 is supported
    /// True when out-of-bounds buffer reads are guaranteed to return zero
    /// rather than being undefined. False on portability drivers such as
    /// MoltenVK.
    bool IsRobustBufferAccess2Supported() const {
        return robust_buffer_access2;
    }

    /// True when a null descriptor may be bound and reads from it return zero.
    bool IsNullDescriptorSupported() const {
        return null_descriptor;
    }

    bool IsMaintenance8Supported() const {
        return maintenance_8;
    }

    /// FDM was enabled on this device for host presentation passes.
    bool IsFdmSupported() const {
        return fdm_enabled;
    }
    bool IsFdmDynamicSupported() const {
        return fdm_enabled && fdm_capabilities.fragment_density_map_dynamic;
    }

    /// True when guest graphics pipelines may select a coarse fragment rate
    /// with VK_KHR_fragment_shading_rate. This is independent of FDM and is
    /// the low-overhead path for dynamic rendering targets.
    bool IsPipelineFragmentShadingRateSupported() const {
        return fragment_shading_rate_enabled &&
               fragment_shading_rate_features.pipelineFragmentShadingRate;
    }

    const FragmentShadingRates& GetFragmentShadingRates() const {
        return fragment_shading_rates;
    }

    const vk::PhysicalDeviceFragmentShadingRatePropertiesKHR&
    FragmentShadingRateProperties() const {
        return fragment_shading_rate_properties;
    }

    const spatial::foveation::vulkan::Capabilities& FdmCapabilities() const {
        return fdm_capabilities;
    }

    /// Returns true if VK_EXT_attachment_feedback_loop_layout is supported
    bool IsAttachmentFeedbackLoopLayoutSupported() const {
        return attachment_feedback_loop;
    }

    /// Returns true when VK_EXT_custom_border_color is supported
    bool IsCustomBorderColorSupported() const {
        return custom_border_color;
    }

    /// Returns true when VK_EXT_shader_stencil_export is supported
    bool IsShaderStencilExportSupported() const {
        return shader_stencil_export;
    }

    /// Returns true when VK_EXT_depth_clip_control is supported
    bool IsDepthClipControlSupported() const {
        return depth_clip_control;
    }

    /// Returns true when VK_EXT_depth_clip_enable is supported
    bool IsDepthClipEnableSupported() const {
        return depth_clip_enable;
    }

    /// Returns true when VK_EXT_depth_range_unrestricted is supported
    bool IsDepthRangeUnrestrictedSupported() const {
        return depth_range_unrestricted;
    }

    /// Returns true when VK_EXT_extended_dynamic_state3 is supported
    bool IsExtendedDynamicState3Supported() const {
        return dynamic_state_3;
    }

    /// Returns true when the extendedDynamicState3ColorWriteMask feature of
    /// VK_EXT_extended_dynamic_state3 is supported.
    bool IsDynamicColorWriteMaskSupported() const {
        return dynamic_state_3 && dynamic_state_3_features.extendedDynamicState3ColorWriteMask;
    }

    /// Returns true when VK_EXT_vertex_input_dynamic_state is supported.
    bool IsVertexInputDynamicState() const {
        return vertex_input_dynamic_state;
    }

    /// Returns true when VK_KHR_fragment_shader_barycentric is supported.
    bool IsFragmentShaderBarycentricSupported() const {
        return fragment_shader_barycentric;
    }

    /// Returns true when VK_AMD_shader_explicit_vertex_parameter is supported.
    bool IsAmdShaderExplicitVertexParameterSupported() const {
        return amd_shader_explicit_vertex_parameter;
    }

    /// Returns true when VK_EXT_primitive_topology_list_restart is supported for regular lists.
    bool IsListRestartSupported() const {
        return list_restart && list_restart_features.primitiveTopologyListRestart;
    }

    /// Returns true when VK_EXT_primitive_topology_list_restart is supported for patch lists.
    bool IsPatchListRestartSupported() const {
        return list_restart && list_restart_features.primitiveTopologyPatchListRestart;
    }

    /// Returns true when VK_EXT_provoking_vertex is supported.
    bool IsProvokingVertexSupported() const {
        return provoking_vertex;
    }

    /// Returns true when VK_AMD_shader_image_load_store_lod is supported.
    bool IsImageLoadStoreLodSupported() const {
        return image_load_store_lod;
    }

    /// Returns true when VK_AMD_gcn_shader is supported.
    bool IsAmdGcnShaderSupported() const {
        return amd_gcn_shader;
    }

    /// Returns true when VK_AMD_shader_trinary_minmax is supported.
    bool IsAmdShaderTrinaryMinMaxSupported() const {
        return amd_shader_trinary_minmax;
    }

    /// Returns true when the shaderBufferFloat32AtomicMinMax feature of
    /// VK_EXT_shader_atomic_float2 is supported.
    bool IsShaderAtomicFloatBuffer32MinMaxSupported() const {
        return shader_atomic_float2 &&
               shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax;
    }

    /// Returns true when the shaderImageFloat32AtomicMinMax feature of
    /// VK_EXT_shader_atomic_float2 is supported.
    bool IsShaderAtomicFloatImage32MinMaxSupported() const {
        return shader_atomic_float2 && shader_atomic_float2_features.shaderImageFloat32AtomicMinMax;
    }

    /// Returns true if 64-bit integer atomic operations can be used on buffers
    bool IsBufferInt64AtomicsSupported() const {
        return vk12_features.shaderBufferInt64Atomics;
    }

    /// Returns true if 64-bit integer atomic operations can be used on shared memory
    bool IsSharedInt64AtomicsSupported() const {
        return vk12_features.shaderSharedInt64Atomics;
    }

    /// Returns true if the subgroup size can be set to match guest subgroup size
    bool IsSubgroupSize64Supported(
        vk::ShaderStageFlagBits stage = vk::ShaderStageFlagBits::eCompute) const {
        return vk13_features.subgroupSizeControl && vk13_props.minSubgroupSize <= 64 &&
               vk13_props.maxSubgroupSize >= 64 &&
               (vk13_props.requiredSubgroupSizeStages & stage) == stage;
    }

    /// Returns true when VK_KHR_workgroup_memory_explicit_layout is supported.
    bool IsWorkgroupMemoryExplicitLayoutSupported() const {
        return workgroup_memory_explicit_layout &&
               workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess;
    }

    /// Returns true if VK_NV_framebuffer_mixed_samples or
    /// VK_AMD_mixed_attachment_samples is supported
    bool IsMixedDepthSamplesSupported() const {
        return nv_framebuffer_mixed_samples || amd_mixed_attachment_samples;
    }

    /// Returns true if VK_AMD_mixed_attachment_samples is supported
    bool IsMixedAnySamplesSupported() const {
        return amd_mixed_attachment_samples;
    }

    /// Returns true when geometry shaders are supported by the device
    bool IsGeometryStageSupported() const {
        return features.geometryShader;
    }

    /// Returns true when tessellation is supported by the device
    bool IsTessellationSupported() const {
        return features.tessellationShader;
    }

    /// Returns true when the shaderSubgroupClock feature of
    /// VK_KHR_shader_clock is supported.
    bool IsShaderSubgroupClockSupported() const {
        return shader_clock && shader_clock_features.shaderSubgroupClock;
    }

    /// Returns the vendor ID of the physical device
    u32 GetVendorID() const {
        return properties.vendorID;
    }

    /// Returns the device ID of the physical device
    u32 GetDeviceID() const {
        return properties.deviceID;
    }

    /// Returns the driver ID.
    bool UseSparseBackingAddresses() const;

    vk::DriverId GetDriverID() const {
        return driver_id;
    }

    /// Returns the current driver version provided in Vulkan-formatted version numbers.
    u32 GetDriverVersion() const {
        return properties.driverVersion;
    }

    DriverLease GetDriverLease() const { return driver; }

    /// Returns the current Vulkan API version provided in Vulkan-formatted version numbers.
    u32 ApiVersion() const {
        return properties.apiVersion;
    }

    /// Returns the vendor name reported from Vulkan.
    std::string_view GetVendorName() const {
        return vendor_name;
    }

    /// Returns the list of available extensions.
    std::span<const std::string> GetAvailableExtensions() const {
        return available_extensions;
    }

    /// Returns the device name.
    std::string_view GetModelName() const {
        return properties.deviceName;
    }

    /// Selected device for status displays, e.g. "AMD Radeon RX 7600M XT (discrete, 1 of 2)".
    std::string DeviceSummary() const;

    /// Number of Vulkan physical devices this instance enumerated.
    std::size_t PhysicalDeviceCount() const {
        return physical_devices.size();
    }

    /// Returns if the device is an integrated GPU.
    bool IsIntegrated() const {
        return properties.deviceType == vk::PhysicalDeviceType::eIntegratedGpu;
    }

    /// Returns if the device is a discrete GPU (device memory is behind PCIe).
    bool IsDiscrete() const {
        return properties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
    }

    /// Returns the pipeline cache unique identifier
    const auto GetPipelineCacheUUID() const {
        return properties.pipelineCacheUUID;
    }

    /// Returns the minimum required alignment for uniforms
    vk::DeviceSize UniformMinAlignment() const {
        return properties.limits.minUniformBufferOffsetAlignment;
    }

    /// Returns the minimum required alignment for storage buffers
    vk::DeviceSize StorageMinAlignment() const {
        return properties.limits.minStorageBufferOffsetAlignment;
    }

    /// Returns the minimum alignment required for accessing host-mapped device memory
    vk::DeviceSize NonCoherentAtomSize() const {
        return properties.limits.nonCoherentAtomSize;
    }

    /// Returns the subgroup size of the selected physical device.
    u32 SubgroupSize() const {
        return vk11_props.subgroupSize;
    }

    /// Returns true if compute and fragment shaders support clustered subgroup arithmetic.
    bool IsSubgroupClusteredReduceSupported() const {
        constexpr auto ops =
            vk::SubgroupFeatureFlagBits::eArithmetic | vk::SubgroupFeatureFlagBits::eClustered;
        constexpr auto stages =
            vk::ShaderStageFlagBits::eCompute | vk::ShaderStageFlagBits::eFragment;
        return (vk11_props.subgroupSupportedOperations & ops) == ops &&
               (vk11_props.subgroupSupportedStages & stages) == stages;
    }

    /// Returns the maximum size of compute shared memory.
    u32 MaxComputeSharedMemorySize() const {
        return properties.limits.maxComputeSharedMemorySize;
    }

    /// Returns the maximum sampler LOD bias.
    float MaxSamplerLodBias() const {
        return properties.limits.maxSamplerLodBias;
    }

    /// Returns the maximum sampler anisotropy.
    float MaxSamplerAnisotropy() const {
        return properties.limits.maxSamplerAnisotropy;
    }

    /// Returns the maximum number of push descriptors.
    const GpuReshape::Adapter& GpuReshapeAdapter() const { return gpu_reshape; }

    vk::DescriptorSetLayoutCreateFlags HostDescriptorFlags() const {
        return gpu_reshape.IsActive() ? vk::DescriptorSetLayoutCreateFlags{} :
            vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
    }

    u32 MaxPushDescriptors() const {
        if (gpu_reshape.IsActive()) return 0;
        return push_descriptor_props.maxPushDescriptors;
    }

    /// Returns the maximum size of a single VkDeviceMemory
    vk::DeviceSize MaxMemoryAllocationSize() const {
        return vk11_props.maxMemoryAllocationSize;
    }

    /// Returns the largest VkBuffer the device supports.
    vk::DeviceSize MaxBufferSize() const {
        return vk13_props.maxBufferSize;
    }

    /// Returns the vulkan 1.2 physical device properties.
    const vk::PhysicalDeviceVulkan12Properties& GetVk12Properties() const noexcept {
        return vk12_props;
    }

    /// Returns the memory properties of the physical device.
    const vk::PhysicalDeviceMemoryProperties& GetMemoryProperties() const noexcept {
        return memory_properties;
    }

    /// Returns true if shaders can declare the ClipDistance attribute
    bool IsShaderClipDistanceSupported() const {
        return features.shaderClipDistance;
    }

    /// Returns the maximim viewport width.
    u32 GetMaxViewportWidth() const {
        return properties.limits.maxViewportDimensions[0];
    }

    /// Returns the maximum viewport height.
    u32 GetMaxViewportHeight() const {
        return properties.limits.maxViewportDimensions[1];
    }

    /// Returns the maximum render area width.
    u32 GetMaxFramebufferWidth() const {
        return properties.limits.maxFramebufferWidth;
    }

    /// Returns the maximum render area height.
    u32 GetMaxFramebufferHeight() const {
        return properties.limits.maxFramebufferHeight;
    }

    /// Returns the maximum number of samplers that can be allocated at once.
    u32 GetMaxSamplerAllocationCount() const {
        if (driver_id == vk::DriverId::eMesaKosmickrisp) {
            // FIXME: KosmicKrisp has an internal 1024 unique sampler limit before
            // vkCreateSampler starts returning VK_ERROR_OUT_OF_HOST_MEMORY. Work
            // around this for now by reducing the value to 1024.
            return 1024;
        }
        return properties.limits.maxSamplerAllocationCount;
    }

    // Same concrete attachment tuple used by Image after optional storage is removed.
    vk::SampleCountFlags GetAttachmentSampleCounts(vk::Format format, bool depth) const {
        if (format == vk::Format::eUndefined) return {};
        const auto result = physical_device.getImageFormatProperties2({
            .format = format, .type = vk::ImageType::e2D, .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc |
                     vk::ImageUsageFlagBits::eTransferDst | (depth
                         ? vk::ImageUsageFlagBits::eDepthStencilAttachment
                         : vk::ImageUsageFlagBits::eColorAttachment),
            .flags = vk::ImageCreateFlagBits::eMutableFormat | vk::ImageCreateFlagBits::eExtendedUsage});
        return result.result == vk::Result::eSuccess
            ? result.value.imageFormatProperties.sampleCounts : vk::SampleCountFlags{};
    }

    /// Returns the sample count flags supported by color buffers.
    vk::SampleCountFlags GetColorSampleCounts() const {
        return properties.limits.framebufferColorSampleCounts;
    }

    /// Returns the sample count flags supported by depth buffer.
    vk::SampleCountFlags GetDepthSampleCounts() const {
        return properties.limits.framebufferDepthSampleCounts &
               properties.limits.framebufferStencilSampleCounts;
    }

    /// Returns true if logic ops are supported by the device.
    bool IsLogicOpSupported() const {
        return features.logicOp;
    }

    /// Returns whether VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT is supported on compressed
    /// images.
    bool IsBlockTexelViewSupported() const {
        return supports_block_texel_view;
    }

    /// Returns whether VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT is supported on 3D images
    bool Is2dViewOf3dSupported() const {
        return image_2d_view_of_3d && image_2d_view_of_3d_features.image2DViewOf3D &&
               image_2d_view_of_3d_features.sampler2DViewOf3D;
    }

    /// Returns whether VK_EXT_image_view_min_lod is supported.
    bool IsImageViewMinLodSupported() const {
        return image_view_min_lod;
    }

    /// Returns whether shaderStorageImageMultisample is supported.
    bool IsMultisampleStorageImageSupported() const {
        return features.shaderStorageImageMultisample;
    }

    /// Returns whether the device can report memory usage.
    bool CanReportMemoryUsage() const {
        return supports_memory_budget;
    }

    /// Returns the amount of memory used and, when requested, the driver's current budget for
    /// the same heaps. The budget changes with free system memory on UMA devices.
    [[nodiscard]] u64 GetDeviceMemoryUsage(u64* budget = nullptr) const;

    /// Returns the total memory budget available to the device.
    [[nodiscard]] u64 GetTotalMemoryBudget() const {
        return total_memory_budget;
    }

    /// Determines if a format is supported for a set of feature flags.
    [[nodiscard]] bool IsFormatSupported(vk::Format format, vk::FormatFeatureFlags2 flags) const;

private:
    /// Creates the logical device opportunistically enabling extensions
    bool CreateDevice();

    /// Creates the VMA allocator handle
    void CreateAllocator();

    /// Collects various information from the device.
    void CollectDeviceParameters();
    void CollectPhysicalMemoryInfo();
    void CollectImageFormatInfo();
    void CollectToolingInfo();
    bool renderdoc_attached{};

    /// Gets the supported feature flags for a format.
    [[nodiscard]] vk::FormatFeatureFlags2 GetFormatFeatureFlags(vk::Format format) const;

private:
    const VideoCore::ScalePolicySnapshot scale_policy;
    const bool force_disable_msaa;
    u32 max_host_samples{64};
    std::unique_lock<std::mutex> dispatcher_lease;
    std::shared_ptr<Core::Diagnostics::DiagnosticsPublisher> diagnostics{Core::Diagnostics::DiagnosticsHub::Instance().Acquire()};
    DriverLease driver; // Destroyed after every Vulkan child and the instance.
    std::shared_ptr<OpenXr::Runtime> xr_runtime; // Session stops before Vulkan teardown.
    vk::UniqueInstance instance;
    vk::PhysicalDevice physical_device;
    vk::UniqueDevice device;
    GpuReshape::Adapter gpu_reshape; // SDK dies before device, explicit restore after renderer drain.
    PFN_vkGetDeviceProcAddr downstream_device_proc{};
    std::shared_ptr<Common::Profiler::GpuTimingState> gpu_timing = std::make_shared<Common::Profiler::GpuTimingState>();
    bool calibrated_timestamps_enabled{};
    vk::PhysicalDeviceProperties properties;
    vk::PhysicalDeviceMemoryProperties memory_properties;
    vk::PhysicalDeviceVulkan11Properties vk11_props;
    vk::PhysicalDeviceVulkan12Properties vk12_props;
    vk::PhysicalDeviceVulkan13Properties vk13_props;
    vk::PhysicalDevicePushDescriptorPropertiesKHR push_descriptor_props;
    vk::PhysicalDeviceFeatures features;
    vk::PhysicalDeviceVulkan12Features vk12_features;
    vk::PhysicalDeviceVulkan13Features vk13_features;
    vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT dynamic_state_3_features;
    vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT shader_atomic_float2_features;
    vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR
        workgroup_memory_explicit_layout_features;
    vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT image_2d_view_of_3d_features;
    vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT list_restart_features;
    vk::PhysicalDeviceFragmentShadingRateFeaturesKHR fragment_shading_rate_features;
    vk::PhysicalDeviceFragmentShadingRatePropertiesKHR fragment_shading_rate_properties;
    vk::PhysicalDeviceShaderClockFeaturesKHR shader_clock_features;
    vk::DriverIdKHR driver_id;
    vk::UniqueDebugUtilsMessengerEXT debug_callback{};
    std::string vendor_name;
    VmaAllocator allocator{};
    vk::Queue present_queue;
    vk::Queue graphics_queue;
    vk::Queue transfer_queue;
    std::optional<u32> transfer_queue_family_index;
    mutable std::mutex queue_mutex;
    std::unique_ptr<SubmissionWorker> submissions;
    std::vector<vk::PhysicalDevice> physical_devices;
    std::vector<std::string> available_extensions;
    std::unordered_map<vk::Format, vk::FormatProperties3> format_properties;
    TracyVkCtx profiler_context{};
    u32 queue_family_index{0};
    bool custom_border_color{};
    bool fragment_shader_barycentric{};
    bool amd_shader_explicit_vertex_parameter{};
    bool depth_clip_control{};
    bool depth_clip_enable{};
    bool dynamic_state_3{};
    bool depth_range_unrestricted{};
    bool vertex_input_dynamic_state{};
    bool list_restart{};
    bool provoking_vertex{};
    bool shader_stencil_export{};
    bool image_load_store_lod{};
    bool amd_gcn_shader{};
    bool amd_shader_trinary_minmax{};
    bool nv_framebuffer_mixed_samples{};
    bool amd_mixed_attachment_samples{};
    bool shader_atomic_float{};
    bool shader_atomic_float2{};
    bool workgroup_memory_explicit_layout{};
    bool maintenance_5{};
    bool maintenance_8{};
    bool robust_buffer_access2{};
    bool robust_image_access2{};
    bool null_descriptor{};
    bool attachment_feedback_loop{};
    bool image_2d_view_of_3d{};
    bool image_view_min_lod{};
    bool fragment_shading_rate_enabled{};
    FragmentShadingRates fragment_shading_rates{};
    bool fdm_enabled{};
    spatial::foveation::vulkan::Capabilities fdm_capabilities{};
    bool shader_clock{};
    bool supports_memory_budget{};
    bool supports_block_texel_view{};
    u64 total_memory_budget{};
    std::vector<size_t> valid_heaps;
};

} // namespace Vulkan
