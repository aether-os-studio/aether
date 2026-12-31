#include <aether/syscall.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "vulkan-shader.h"

enum { GROUPS = 16, ELEMENTS = GROUPS * 64 };

static void message(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

static void check(VkResult result, int line) {
    if (result == VK_SUCCESS)
        return;
    char *detail;
    if (asprintf(&detail, "vulkan: line %d failed (%d)", line, result) >= 0) {
        message(detail);
        free(detail);
    }
    exit(1);
}
#define TEST(call) check((call), __LINE__)

static void run(VkPhysicalDevice gpu) {
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(gpu, &properties);
    message(properties.deviceName);
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, NULL);
    VkQueueFamilyProperties *queues = calloc(count, sizeof(*queues));
    if (!queues)
        exit(1);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, queues);
    uint32_t family = 0;
    while (family < count &&
           !(queues[family].queueFlags & VK_QUEUE_COMPUTE_BIT))
        ++family;
    free(queues);
    if (family == count)
        exit(1);
    VkDevice device;
    const float priority = 1;
    VkDeviceQueueCreateInfo qi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority};
    TEST(vkCreateDevice(
        gpu,
        &(VkDeviceCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                              .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qi},
        NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    VkBuffer buffer;
    VkDeviceMemory memory;
    TEST(vkCreateBuffer(
        device,
        &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              .size = ELEMENTS * sizeof(uint32_t),
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT},
        NULL, &buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buffer, &req);

    VkPhysicalDeviceMemoryProperties memory_properties;
    vkGetPhysicalDeviceMemoryProperties(gpu, &memory_properties);
    VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (
        type < memory_properties.memoryTypeCount &&
        (!(req.memoryTypeBits & (1U << type)) ||
         (memory_properties.memoryTypes[type].propertyFlags & flags) != flags))
        ++type;
    if (type == memory_properties.memoryTypeCount)
        exit(1);
    TEST(vkAllocateMemory(
        device,
        &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = req.size,
                                .memoryTypeIndex = type},
        NULL, &memory));
    TEST(vkBindBufferMemory(device, buffer, memory, 0));
    uint32_t *values;
    TEST(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, (void **)&values));
    VkShaderModule module;
    TEST(vkCreateShaderModule(
        device,
        &(VkShaderModuleCreateInfo){
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(program),
            .pCode = program},
        NULL, &module));
    VkDescriptorSetLayout set_layout;
    VkDescriptorSetLayoutBinding binding = {
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    TEST(vkCreateDescriptorSetLayout(
        device,
        &(VkDescriptorSetLayoutCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 1,
            .pBindings = &binding},
        NULL, &set_layout));
    VkDescriptorPool pool;
    VkDescriptorPoolSize ps = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                               .descriptorCount = 1};
    TEST(vkCreateDescriptorPool(
        device,
        &(VkDescriptorPoolCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 1,
            .poolSizeCount = 1,
            .pPoolSizes = &ps},
        NULL, &pool));
    VkDescriptorSet ds;
    TEST(vkAllocateDescriptorSets(
        device,
        &(VkDescriptorSetAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = pool,
            .descriptorSetCount = 1,
            .pSetLayouts = &set_layout},
        &ds));
    VkDescriptorBufferInfo db = {.buffer = buffer, .range = VK_WHOLE_SIZE};
    vkUpdateDescriptorSets(
        device, 1,
        &(VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                .dstSet = ds,
                                .descriptorCount = 1,
                                .descriptorType =
                                    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                .pBufferInfo = &db},
        0, NULL);
    VkPipelineLayout layout;
    TEST(vkCreatePipelineLayout(
        device,
        &(VkPipelineLayoutCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1,
            .pSetLayouts = &set_layout},
        NULL, &layout));
    VkPipeline pipeline;
    TEST(vkCreateComputePipelines(
        device, VK_NULL_HANDLE, 1,
        &(VkComputePipelineCreateInfo){
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .layout = layout,
            .stage = {.sType =
                          VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                      .module = module,
                      .pName = "main"}},
        NULL, &pipeline));
    VkCommandPool cp;
    TEST(vkCreateCommandPool(
        device,
        &(VkCommandPoolCreateInfo){
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = family},
        NULL, &cp));
    VkCommandBuffer cmd;
    TEST(vkAllocateCommandBuffers(
        device,
        &(VkCommandBufferAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = cp,
            .commandBufferCount = 1},
        &cmd));
    TEST(vkBeginCommandBuffer(
        cmd, &(VkCommandBufferBeginInfo){
                 .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1,
                            &ds, 0, NULL);
    vkCmdDispatch(cmd, GROUPS, 1, 1);
    VkMemoryBarrier visible = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &visible, 0, NULL, 0,
                         NULL);
    TEST(vkEndCommandBuffer(cmd));

    VkFence fence;
    TEST(vkCreateFence(
        device,
        &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO},
        NULL, &fence));
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                 .commandBufferCount = 1,
                                 .pCommandBuffers = &cmd};
    for (uint32_t pass = 1; pass <= 4; pass++) {
        for (uint32_t i = 0; i < ELEMENTS; i++)
            values[i] = pass + i;
        TEST(vkQueueSubmit(queue, 1, &submit, fence));
        TEST(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
        for (uint32_t i = 0; i < ELEMENTS; i++)
            if (values[i] != (pass + i) * 3 + i * i) {
                message("vulkan: incorrect compute result");
                exit(1);
            }
        TEST(vkResetFences(device, 1, &fence));
    }
    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, cp, NULL);
    vkDestroyPipeline(device, pipeline, NULL);
    vkDestroyPipelineLayout(device, layout, NULL);
    vkDestroyShaderModule(device, module, NULL);
    vkDestroyDescriptorPool(device, pool, NULL);
    vkDestroyDescriptorSetLayout(device, set_layout, NULL);
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
    vkDestroyDevice(device, NULL);
}

int port_main(int argc, char **argv, char **env) {
    (void)argc;
    (void)argv;
    (void)env;
    VkInstance instance;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "Aether compute",
                             .apiVersion = VK_API_VERSION_1_1};
    TEST(vkCreateInstance(
        &(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                .pApplicationInfo = &app},
        NULL, &instance));
    uint32_t count = 0;
    TEST(vkEnumeratePhysicalDevices(instance, &count, NULL));
    if (!count)
        return 1;
    VkPhysicalDevice *devices = calloc(count, sizeof(*devices));
    if (!devices)
        return 1;
    TEST(vkEnumeratePhysicalDevices(instance, &count, devices));
    for (uint32_t i = 0; i < count; i++)
        run(devices[i]);
    free(devices);
    vkDestroyInstance(instance, NULL);
    message("vulkan: compute, host visibility and fence reuse passed");
    return 0;
}
