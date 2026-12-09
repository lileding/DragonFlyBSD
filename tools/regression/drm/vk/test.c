/* Offscreen Vulkan 1.3 tests for the X1. No swapchain or DRM master. */
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define VK(call)                                                                                 \
    do {                                                                                         \
        VkResult r = (call);                                                                     \
        if (r != VK_SUCCESS)                                                                     \
            errx(1, "%s: VkResult %d", #call, r);                                                \
    } while (0)
#define W 256
#define N (W * W)
#define BYTES (N * 4)
#define STAGES (VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT)
static const uint32_t vert[] =
#include "vert.h"
    ;
static const uint32_t frag[] =
#include "frag.h"
    ;
static const uint32_t comp[] =
#include "comp.h"
    ;

static VkDevice dev;
static VkPhysicalDevice gpu;
static VkQueue queue;
static VkCommandBuffer cmd;
static VkFence fence;
static VkPipelineLayout layout;
static VkPipeline graphics, compute;
static VkDescriptorSet set;
static VkImage image;
static VkImageView view;
static VkBuffer buffer;
static uint32_t *mapped;
static const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
static const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static VkDeviceMemory alloc_mem(VkMemoryRequirements req, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(gpu, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) ||
            (props.memoryTypes[i].propertyFlags & flags) != flags)
            continue;
        VkDeviceMemory mem;
        VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .allocationSize = req.size,
                                     .memoryTypeIndex = i};
        VK(vkAllocateMemory(dev, &info, NULL, &mem));
        return mem;
    }
    errx(1, "No memory type for flags %#x", flags);
}

static VkPipelineShaderStageCreateInfo stage(VkShaderStageFlagBits bit, const uint32_t *code,
                                             size_t size) {
    VkShaderModuleCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkPipelineShaderStageCreateInfo s = {.sType =
                                             VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                         .stage = bit,
                                         .pName = "main"};
    VK(vkCreateShaderModule(dev, &info, NULL, &s.module));
    return s;
}

static void make_graphics(void) {
    VkPipelineShaderStageCreateInfo stages[] = {
        stage(VK_SHADER_STAGE_VERTEX_BIT, vert, sizeof(vert)),
        stage(VK_SHADER_STAGE_FRAGMENT_BIT, frag, sizeof(frag))};
    VkPipelineRenderingCreateInfo rendering = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &format};
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport viewport = {0, 0, W, W, 0, 1};
    VkRect2D rect = {{0, 0}, {W, W}};
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .pViewports = &viewport,
        .scissorCount = 1,
        .pScissors = &rect};
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState att = {.colorWriteMask = 0xf};
    VkPipelineColorBlendStateCreateInfo blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &att};
    VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                       .pNext = &rendering,
                                       .stageCount = 2,
                                       .pStages = stages,
                                       .pVertexInputState = &vi,
                                       .pInputAssemblyState = &ia,
                                       .pViewportState = &vp,
                                       .pRasterizationState = &rs,
                                       .pMultisampleState = &ms,
                                       .pColorBlendState = &blend,
                                       .layout = layout};
    VK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &graphics));
    for (int i = 0; i < 2; i++)
        vkDestroyShaderModule(dev, stages[i].module, NULL);
}

static void draw(void) {
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                              .image = image,
                              .subresourceRange = range,
                              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                              .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                              .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1,
                         &b);
    VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                   .imageView = view,
                                   .imageLayout = b.newLayout,
                                   .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                   .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                   .clearValue.color.float32 = {0, 0, 1, 1}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                          .renderArea.extent = {W, W},
                          .layerCount = 1,
                          .colorAttachmentCount = 1,
                          .pColorAttachments = &a};
    vkCmdBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
    b.oldLayout = b.newLayout;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcAccessMask = b.dstAccessMask;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {W, W, 1}};
    vkCmdCopyImageToBuffer(cmd, image, b.newLayout, buffer, 1, &region);
}

static void run(int is_draw, uint32_t seed) {
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkResetCommandBuffer(cmd, 0));
    VK(vkBeginCommandBuffer(cmd, &begin));
    vkCmdPushConstants(cmd, layout, STAGES, 0, sizeof(seed), &seed);
    if (is_draw)
        draw();
    else {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
        vkCmdDispatch(cmd, N / 64, 1, 1);
    }
    VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                          .srcAccessMask =
                              is_draw ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_SHADER_WRITE_BIT,
                          .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(
        cmd, is_draw ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    VK(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    VK(vkResetFences(dev, 1, &fence));
    VK(vkQueueSubmit(queue, 1, &submit, fence));
    VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ULL));

    /* Compose 64 affine steps modulo 2^32 once for the CPU reference. */
    uint32_t mul = 1, add = 0;
    for (int j = 0; j < 64; j++) {
        mul *= 1664525u;
        add = add * 1664525u + 1013904223u;
    }
    for (uint32_t i = 0; i < N; i++) {
        uint32_t expect = (i ^ seed) * mul + add;
        if (is_draw) {
            uint32_t color = (seed & 1) ? 0xff00ff00u : 0xff0000ffu;
            expect = (i % W + i / W < W - 1) ? color : 0xffff0000u;
        }
        if (mapped[i] != expect)
            errx(1, "%s seed=%u index=%u got=%08x expected=%08x", is_draw ? "draw" : "compute",
                 seed, i, mapped[i], expect);
    }
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    if (argc != 3 || (strcmp(argv[1], "intel") && strcmp(argv[1], "software")))
        errx(1, "usage: vk-test intel|software seconds (0..600)");
    char *end;
    long seconds = strtol(argv[2], &end, 10);
    if (end == argv[2] || *end || seconds < 0 || seconds > 600)
        errx(1, "invalid duration");
    int sw = !strcmp(argv[1], "software");
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "X1 Vulkan regression",
                             .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ic = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                               .pApplicationInfo = &app};
    VkInstance instance;
    VK(vkCreateInstance(&ic, NULL, &instance));
    VkPhysicalDevice devices[16];
    uint32_t count = 16;
    VK(vkEnumeratePhysicalDevices(instance, &count, devices));
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        printf("Device %s [%04x:%04x]\n", p.deviceName, p.vendorID, p.deviceID);
        if (sw ? p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU
               : (p.vendorID == 0x8086 && p.deviceID == 0x9a49 &&
                  p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)) {
            gpu = devices[i];
            break;
        }
    }
    if (!gpu)
        errx(1, "Required %s device not found", argv[1]);
    VkQueueFamilyProperties families[32];
    count = 32;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, families);
    uint32_t q = 0;
    VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    while (q < count && (families[q].queueFlags & need) != need)
        ++q;
    if (q == count)
        errx(1, "No graphics+compute queue");
    float priority = 1;
    VkDeviceQueueCreateInfo qc = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                  .queueFamilyIndex = q,
                                  .queueCount = 1,
                                  .pQueuePriorities = &priority};
    VkPhysicalDeviceDynamicRenderingFeatures dr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES,
        .dynamicRendering = VK_TRUE};
    VkDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                             .pNext = &dr,
                             .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qc};
    VK(vkCreateDevice(gpu, &dc, NULL, &dev));
    vkGetDeviceQueue(dev, q, 0, &queue);
    VkCommandPool pool;
    VkCommandPoolCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                  .queueFamilyIndex = q};
    VK(vkCreateCommandPool(dev, &pc, NULL, &pool));
    VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                      .commandPool = pool,
                                      .commandBufferCount = 1};
    VK(vkAllocateCommandBuffers(dev, &ca, &cmd));
    VkFenceCreateInfo fc = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(dev, &fc, NULL, &fence));
    VkBufferCreateInfo bc = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             .size = BYTES,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VK(vkCreateBuffer(dev, &bc, NULL, &buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buffer, &req);
    VkDeviceMemory host = alloc_mem(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkBindBufferMemory(dev, buffer, host, 0));
    void *ptr;
    VK(vkMapMemory(dev, host, 0, BYTES, 0, &ptr));
    mapped = ptr;
    VkImageCreateInfo im = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                            .imageType = VK_IMAGE_TYPE_2D,
                            .format = format,
                            .extent = {W, W, 1},
                            .mipLevels = 1,
                            .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT,
                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VK(vkCreateImage(dev, &im, NULL, &image));
    vkGetImageMemoryRequirements(dev, image, &req);
    VkDeviceMemory local = alloc_mem(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkBindImageMemory(dev, image, local, 0));
    VkImageViewCreateInfo iv = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                .image = image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = format,
                                .subresourceRange = range};
    VK(vkCreateImageView(dev, &iv, NULL, &view));
    VkDescriptorSetLayoutBinding binding = {.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                            .descriptorCount = 1,
                                            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo sl = {.sType =
                                              VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .bindingCount = 1,
                                          .pBindings = &binding};
    VkDescriptorSetLayout dsl;
    VK(vkCreateDescriptorSetLayout(dev, &sl, NULL, &dsl));
    VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo dp = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                     .maxSets = 1,
                                     .poolSizeCount = 1,
                                     .pPoolSizes = &size};
    VkDescriptorPool descriptors;
    VK(vkCreateDescriptorPool(dev, &dp, NULL, &descriptors));
    VkDescriptorSetAllocateInfo da = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                      .descriptorPool = descriptors,
                                      .descriptorSetCount = 1,
                                      .pSetLayouts = &dsl};
    VK(vkAllocateDescriptorSets(dev, &da, &set));
    VkDescriptorBufferInfo bi = {buffer, 0, BYTES};
    VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                  .dstSet = set,
                                  .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                  .pBufferInfo = &bi};
    vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);
    VkPushConstantRange push = {STAGES, 0, 4};
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .setLayoutCount = 1,
                                     .pSetLayouts = &dsl,
                                     .pushConstantRangeCount = 1,
                                     .pPushConstantRanges = &push};
    VK(vkCreatePipelineLayout(dev, &pl, NULL, &layout));
    puts("DRAW begin");
    make_graphics();
    run(1, 0);
    puts("DRAW PASS 65536 pixels");
    fsync(STDOUT_FILENO);
    puts("COMPUTE begin");
    VkComputePipelineCreateInfo cp = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage =
                                          stage(VK_SHADER_STAGE_COMPUTE_BIT, comp, sizeof(comp)),
                                      .layout = layout};
    VK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, NULL, &compute));
    vkDestroyShaderModule(dev, cp.stage.module, NULL);
    run(0, 0);
    puts("COMPUTE PASS 65536 integers x 64 steps");
    fsync(STDOUT_FILENO);
    if (seconds) {
        double start = now(), next = start + 5, t;
        uint32_t rounds = 0;
        printf("STRESS begin %ld seconds\n", seconds);
        do {
            ++rounds;
            run(1, rounds);
            run(0, rounds);
            t = now();
            if (t >= next) {
                printf("STRESS %.1fs %u verified pairs\n", t - start, rounds);
                fsync(STDOUT_FILENO);
                next = t + 5;
            }
        } while (t - start < seconds);
        printf("STRESS PASS %.2fs %u draws + %u dispatches\n", t - start, rounds, rounds);
    }
    VK(vkDeviceWaitIdle(dev));
    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyFence(dev, fence, NULL);
    vkDestroyPipeline(dev, graphics, NULL);
    vkDestroyPipeline(dev, compute, NULL);
    vkDestroyPipelineLayout(dev, layout, NULL);
    vkDestroyDescriptorPool(dev, descriptors, NULL);
    vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    vkDestroyImageView(dev, view, NULL);
    vkDestroyImage(dev, image, NULL);
    vkFreeMemory(dev, local, NULL);
    vkUnmapMemory(dev, host);
    vkDestroyBuffer(dev, buffer, NULL);
    vkFreeMemory(dev, host, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(instance, NULL);
    puts(sw ? "SOFTWARE SELF-TEST PASS" : "INTEL VULKAN PASS");
    return 0;
}
