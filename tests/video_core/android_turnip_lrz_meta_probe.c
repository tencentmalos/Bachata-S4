// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone A8XX LRZ metadata probe for Turnip (Odin3).
// Build: NDK aarch64-linux-android33-clang -std=c11 -D_GNU_SOURCE, include
// externals/vulkan-headers/include and Mesa include/android_stub, link -ldl.
// The vertex shader is android_turnip_lrz_meta_probe.vert (glslangValidator -V).
// Environment: PROBE_FILL (fill byte, default 0xa5), PROBE_FROM (diff start offset),
// PROBE_POKE ("off=val,..."), PROBE_SEL ("bv,br" selectors for every slice),
// PROBE_GREATER (GREATER compare), PROBE_QUIET (hashes only).
// Usage: probe <vulkan.ad07xx.so> <width> <height> <pass> [<pass> ...]
//   pass "c<clear>,<z>[,<draws>]" clears depth to <clear> and draws the left half at <z>
//   pass "l,<z>[,<draws>]"        loads depth and draws the whole image at <z>
// The depth image is bound to host-visible memory filled with 0xa5. After every pass the
// tail of the allocation (LRZ buffers, fast-clear flag RAM and metadata) is diffed against
// the previous snapshot, so the dwords the driver and the GPU wrote can be located.
#include <dlfcn.h>
#include <hardware/hwvulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "android_turnip_lrz_meta_probe_vert.h"

#define CHECK(call)                                                                                \
    do {                                                                                           \
        VkResult result = (call);                                                                  \
        if (result != VK_SUCCESS) {                                                                \
            fprintf(stderr, "%s failed: %d\n", #call, result);                                     \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
#define INSTANCE_PROC(name)                                                                        \
    PFN_vk##name name = (PFN_vk##name)hal->GetInstanceProcAddr(instance, "vk" #name);              \
    if (!name) {                                                                                   \
        fprintf(stderr, "Missing vk%s\n", #name);                                                  \
        return 1;                                                                                  \
    }
#define DEVICE_PROC(name)                                                                          \
    PFN_vk##name name = (PFN_vk##name)GetDeviceProcAddr(device, "vk" #name);                       \
    if (!name) {                                                                                   \
        fprintf(stderr, "Missing vk%s\n", #name);                                                  \
        return 1;                                                                                  \
    }

/* sizeof(fd_lrzfc_layout<A8XX>): fc1 4K + fc2 4K + metadata 4K + wrdisbuf 2x2K +
 * compmaskidx 2x8096. The LRZ fast-clear/metadata block is the last thing in the image. */
#define A8XX_LRZFC_SIZE 0x7f40u

static void print_run(uint64_t start, uint64_t len, uint32_t value, uint64_t fc_base) {
    const int before = start < fc_base;
    const uint64_t rel = before ? fc_base - start : start - fc_base;
    printf("  +%#llx (fc%c%#llx) x%llu = %08x\n", (unsigned long long)start, before ? '-' : '+',
           (unsigned long long)rel, (unsigned long long)len, value);
}

static void diff_tail(const uint32_t* now, uint32_t* prev, uint64_t size, uint64_t tail,
                      uint64_t fc_base) {
    uint64_t start = size > tail ? (size - tail) & ~3ull : 0;
    uint64_t run_start = 0, run_len = 0;
    uint32_t run_value = 0;
    int in_run = 0;
    unsigned printed = 0;
    for (uint64_t off = start; off + 4 <= size; off += 4) {
        uint32_t v = now[off / 4];
        int changed = v != prev[off / 4];
        if (changed && in_run && v == run_value && off == run_start + run_len * 4) {
            ++run_len;
            continue;
        }
        if (in_run) {
            print_run(run_start, run_len, run_value, fc_base);
            in_run = 0;
            if (++printed > 400) {
                puts("  ... (truncated)");
                break;
            }
        }
        if (changed) {
            in_run = 1;
            run_start = off;
            run_len = 1;
            run_value = v;
        }
    }
    if (in_run)
        print_run(run_start, run_len, run_value, fc_base);
    memcpy(prev + start / 4, now + start / 4, size - start);
}

int main(int argc, char** argv) {
    setbuf(stdout, NULL);
    if (argc < 5) {
        fprintf(stderr, "usage: %s driver width height pass...\n", argv[0]);
        return 2;
    }
    const uint32_t width = (uint32_t)atoi(argv[2]), height = (uint32_t)atoi(argv[3]);
    void* library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    hw_module_t* module = dlsym(library, HAL_MODULE_INFO_SYM_AS_STR);
    hw_device_t* raw = NULL;
    if (!module || !module->methods ||
        module->methods->open(module, HWVULKAN_DEVICE_0, &raw) != 0 || !raw) {
        fprintf(stderr, "Vulkan HAL open failed\n");
        return 1;
    }
    hwvulkan_device_t* hal = (hwvulkan_device_t*)raw;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "lrz-meta-probe",
                             .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                          .pApplicationInfo = &app};
    VkInstance instance;
    CHECK(hal->CreateInstance(&instance_info, NULL, &instance));
    INSTANCE_PROC(EnumeratePhysicalDevices);
    INSTANCE_PROC(GetPhysicalDeviceProperties2);
    INSTANCE_PROC(GetPhysicalDeviceMemoryProperties);
    INSTANCE_PROC(CreateDevice);
    INSTANCE_PROC(GetDeviceProcAddr);
    uint32_t count = 1;
    VkPhysicalDevice physical;
    CHECK(EnumeratePhysicalDevices(instance, &count, &physical));
    VkPhysicalDeviceDriverProperties driver = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
    GetPhysicalDeviceProperties2(physical, &properties);
    printf("device=%s driver=%s info=%s\n", properties.properties.deviceName, driver.driverName,
           driver.driverInfo);
    if (driver.driverID != VK_DRIVER_ID_MESA_TURNIP)
        return 1;

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                          .queueFamilyIndex = 0,
                                          .queueCount = 1,
                                          .pQueuePriorities = &priority};
    VkPhysicalDeviceVulkan13Features features13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .dynamicRendering = VK_TRUE};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                      .pNext = &features13,
                                      .queueCreateInfoCount = 1,
                                      .pQueueCreateInfos = &queue_info};
    VkDevice device;
    CHECK(CreateDevice(physical, &device_info, NULL, &device));
    DEVICE_PROC(GetDeviceQueue);
    DEVICE_PROC(CreateImage);
    DEVICE_PROC(GetImageMemoryRequirements);
    DEVICE_PROC(AllocateMemory);
    DEVICE_PROC(MapMemory);
    DEVICE_PROC(InvalidateMappedMemoryRanges);
    DEVICE_PROC(FlushMappedMemoryRanges);
    DEVICE_PROC(BindImageMemory);
    DEVICE_PROC(CreateImageView);
    DEVICE_PROC(CreateShaderModule);
    DEVICE_PROC(CreatePipelineLayout);
    DEVICE_PROC(CreateGraphicsPipelines);
    DEVICE_PROC(CreateCommandPool);
    DEVICE_PROC(AllocateCommandBuffers);
    DEVICE_PROC(ResetCommandBuffer);
    DEVICE_PROC(BeginCommandBuffer);
    DEVICE_PROC(EndCommandBuffer);
    DEVICE_PROC(CmdPipelineBarrier);
    DEVICE_PROC(CmdBeginRendering);
    DEVICE_PROC(CmdEndRendering);
    DEVICE_PROC(CmdBindPipeline);
    DEVICE_PROC(CmdPushConstants);
    DEVICE_PROC(CmdDraw);
    DEVICE_PROC(CreateFence);
    DEVICE_PROC(ResetFences);
    DEVICE_PROC(QueueSubmit);
    DEVICE_PROC(WaitForFences);
    VkQueue queue;
    GetDeviceQueue(device, 0, 0, &queue);

    VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_D32_SFLOAT,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage image;
    CHECK(CreateImage(device, &image_info, NULL, &image));
    VkMemoryRequirements req;
    GetImageMemoryRequirements(device, image, &req);
    VkPhysicalDeviceMemoryProperties mem_props;
    GetPhysicalDeviceMemoryProperties(physical, &mem_props);
    uint32_t type = UINT32_MAX;
    const VkMemoryPropertyFlags want =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
        if ((req.memoryTypeBits & (1u << i)) &&
            (mem_props.memoryTypes[i].propertyFlags & want) == want) {
            type = i;
            break;
        }
    }
    printf("image %ux%u D32: size=%#llx alignment=%#llx type=%u\n", width, height,
           (unsigned long long)req.size, (unsigned long long)req.alignment, type);
    if (type == UINT32_MAX)
        return 1;
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                  .allocationSize = req.size,
                                  .memoryTypeIndex = type};
    VkDeviceMemory memory;
    CHECK(AllocateMemory(device, &alloc, NULL, &memory));
    uint32_t* map = NULL;
    CHECK(MapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, (void**)&map));
    memset(map, getenv("PROBE_FILL") ? (int)strtol(getenv("PROBE_FILL"), NULL, 0) : 0xa5,
           req.size);
    /* PROBE_POKE="0x46800=1,0x46c00=0": dwords written after the fill, absolute offsets. */
    if (getenv("PROBE_POKE")) {
        char* list = strdup(getenv("PROBE_POKE"));
        for (char* item = strtok(list, ","); item; item = strtok(NULL, ",")) {
            char* eq = strchr(item, '=');
            if (!eq)
                continue;
            *eq = 0;
            const uint64_t off = strtoull(item, NULL, 0);
            const uint32_t value = (uint32_t)strtoul(eq + 1, NULL, 0);
            if (off + 4 <= req.size) {
                map[off / 4] = value;
                printf("poke %#llx = %#x\n", (unsigned long long)off, value);
            }
        }
        free(list);
    }
    VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                                 .memory = memory,
                                 .size = VK_WHOLE_SIZE};
    CHECK(FlushMappedMemoryRanges(device, 1, &range));
    CHECK(BindImageMemory(device, image, memory, 0));
    uint32_t* prev = malloc(req.size);
    memcpy(prev, map, req.size);

    VkImageViewCreateInfo view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_D32_SFLOAT,
        .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
    VkImageView view;
    CHECK(CreateImageView(device, &view_info, NULL, &view));

    VkShaderModuleCreateInfo shader_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                            .codeSize = sizeof(quad_vert_spv),
                                            .pCode = quad_vert_spv};
    VkShaderModule shader;
    CHECK(CreateShaderModule(device, &shader_info, NULL, &shader));
    VkPushConstantRange push = {VK_SHADER_STAGE_VERTEX_BIT, 0, 20};
    VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push};
    VkPipelineLayout layout;
    CHECK(CreatePipelineLayout(device, &layout_info, NULL, &layout));
    VkPipelineShaderStageCreateInfo stage = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT,
        .module = shader,
        .pName = "main"};
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkViewport viewport = {0, 0, (float)width, (float)height, 0, 1};
    VkRect2D scissor = {{0, 0}, {width, height}};
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .pViewports = &viewport,
        .scissorCount = 1,
        .pScissors = &scissor};
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        .depthCompareOp = getenv("PROBE_GREATER") ? VK_COMPARE_OP_GREATER : VK_COMPARE_OP_LESS};
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkPipelineRenderingCreateInfo rendering = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT};
    VkGraphicsPipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rendering,
        .stageCount = 1,
        .pStages = &stage,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pDepthStencilState = &ds,
        .pColorBlendState = &cb,
        .layout = layout};
    VkPipeline pipeline;
    CHECK(CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0};
    VkCommandPool pool;
    CHECK(CreateCommandPool(device, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo cmd_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1};
    VkCommandBuffer cmd;
    CHECK(AllocateCommandBuffers(device, &cmd_info, &cmd));
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(CreateFence(device, &fence_info, NULL, &fence));

    /* fdl6_lrz_layout_init<A8XX> for A830 (3 slices, 1 sample: 192x128 blocks). */
    const uint32_t bw = (width + 191) / 192, bh = (height + 127) / 128;
    const uint32_t lrz_pitch = (bw * 8 + 31) & ~31u;
    const uint64_t layer = (uint64_t)bh * 16 * lrz_pitch * 2 * 3;
    const uint64_t lrz_base = (req.size - (2 * layer + A8XX_LRZFC_SIZE)) & ~0xfffull;
    const uint64_t fc_base = lrz_base + 2 * layer;
    printf("lrz base %#llx (layer %#llx) fc base %#llx\n", (unsigned long long)lrz_base,
           (unsigned long long)layer, (unsigned long long)fc_base);
    /* PROBE_SEL="bv,br": initial current-buffer selectors for every slice. */
    if (getenv("PROBE_SEL")) {
        unsigned bv = 0, br = 0;
        sscanf(getenv("PROBE_SEL"), "%i,%i", (int*)&bv, (int*)&br);
        for (int s = 0; s < 3; ++s) {
            map[(fc_base + 0x2800 + 0x40 * s) / 4] = bv;
            map[(fc_base + 0x2c00 + 0x40 * s) / 4] = br;
        }
        CHECK(FlushMappedMemoryRanges(device, 1, &range));
        memcpy(prev, map, req.size);
        printf("selectors bv=%u br=%u\n", bv, br);
    }
    uint64_t tail = req.size - lrz_base;
    if (getenv("PROBE_FROM")) {
        const uint64_t from = strtoull(getenv("PROBE_FROM"), NULL, 0);
        tail = from < req.size ? req.size - from : 0;
    }
    VkImageLayout layout_now = VK_IMAGE_LAYOUT_UNDEFINED;

    for (int p = 4; p < argc; ++p) {
        const char* spec = argv[p];
        int clear = spec[0] == 'c';
        float clear_value = 0.0f, z = 0.5f;
        int draws = 1;
        if (clear)
            sscanf(spec + 1, "%f,%f,%d", &clear_value, &z, &draws);
        else
            sscanf(spec + 1, ",%f,%d", &z, &draws);
        CHECK(ResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                          .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        CHECK(BeginCommandBuffer(cmd, &begin));
        VkImageMemoryBarrier barrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            .oldLayout = layout_now,
            .newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, 0, 0, NULL, 0, NULL, 1,
                           &barrier);
        layout_now = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        VkRenderingAttachmentInfo depth = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue.depthStencil = {clear_value, 0}};
        VkRenderingInfo render = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                                  .renderArea = scissor,
                                  .layerCount = 1,
                                  .pDepthAttachment = &depth};
        CmdBeginRendering(cmd, &render);
        CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        for (int d = 0; d < draws; ++d) {
            float pc[5] = {-1.0f, -1.0f, clear ? 0.0f : 1.0f, 1.0f, z};
            CmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), pc);
            CmdDraw(cmd, 4, 1, 0, 0);
        }
        CmdEndRendering(cmd);
        VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                           1, &host, 0, NULL, 0, NULL);
        CHECK(EndCommandBuffer(cmd));
        CHECK(ResetFences(device, 1, &fence));
        VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                               .commandBufferCount = 1,
                               .pCommandBuffers = &cmd};
        CHECK(QueueSubmit(queue, 1, &submit, fence));
        CHECK(WaitForFences(device, 1, &fence, VK_TRUE, 5000000000ULL));
        CHECK(InvalidateMappedMemoryRanges(device, 1, &range));
        printf("pass %d %s: clear=%g (%08x) z=%g draws=%d\n", p - 3, spec, clear_value,
               *(uint32_t*)&clear_value, z, draws);
        uint64_t hash = 1469598103934665603ull;
        for (uint64_t i = 0; i < lrz_base / 4; ++i)
            hash = (hash ^ map[i]) * 1099511628211ull;
        printf("  depth plane hash %016llx  selectors bv=%x/%x/%x br=%x/%x/%x\n",
               (unsigned long long)hash, map[(fc_base + 0x2800) / 4],
               map[(fc_base + 0x2840) / 4], map[(fc_base + 0x2880) / 4],
               map[(fc_base + 0x2c00) / 4], map[(fc_base + 0x2c40) / 4],
               map[(fc_base + 0x2c80) / 4]);
        if (!getenv("PROBE_QUIET"))
            diff_tail(map, prev, req.size, tail, fc_base);
        else
            memcpy(prev, map, req.size);
    }
    puts("DONE");
    return 0;
}
