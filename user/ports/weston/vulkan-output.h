#pragma once

/* DRM owns the mapping. The import and the image both live until the
 * renderbuffer is retired, including while a page flip is pending. */
static bool import_framebuffer(struct vulkan_renderbuffer *rb,
                               uint64_t length) {
    struct vulkan_renderer *vr = get_renderer(rb->output->compositor);
    struct vulkan_output_state *vo = get_output_state(rb->output);
    if (!vulkan_device_has(vr, EXTENSION_EXT_EXTERNAL_MEMORY_HOST))
        return false;

    PFN_vkGetMemoryHostPointerPropertiesEXT query =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(
            vr->dev, "vkGetMemoryHostPointerPropertiesEXT");
    if (!query)
        return false;
    const VkExternalMemoryHandleTypeFlagBits handle =
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
        .sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &host};
    vkGetPhysicalDeviceProperties2(vr->phys_dev, &properties);
    VkDeviceSize alignment = host.minImportedHostPointerAlignment;
    if (!alignment || (uintptr_t)rb->buffer % alignment)
        return false;

    VkMemoryHostPointerPropertiesEXT types = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (query(vr->dev, handle, rb->buffer, &types) != VK_SUCCESS)
        return false;
    const VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = handle};
    const VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external,
        .size = (VkDeviceSize)rb->stride * vo->fb_size.height,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer buffer;
    if (vkCreateBuffer(vr->dev, &info, NULL, &buffer) != VK_SUCCESS)
        return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vr->dev, buffer, &req);
    VkDeviceSize size = (req.size + alignment - 1) & ~(alignment - 1);
    int index = find_memory_type(vr, types.memoryTypeBits & req.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (size < req.size || size > length || index < 0)
        goto fail;
    const VkImportMemoryHostPointerInfoEXT import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = handle,
        .pHostPointer = rb->buffer};
    const VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import,
        .allocationSize = size,
        .memoryTypeIndex = index};
    VkDeviceMemory memory;
    if (vkAllocateMemory(vr->dev, &allocation, NULL, &memory) != VK_SUCCESS)
        goto fail;
    if (vkBindBufferMemory(vr->dev, buffer, memory, 0) != VK_SUCCESS) {
        vkFreeMemory(vr->dev, memory, NULL);
        goto fail;
    }
    rb->scanout = buffer;
    rb->scanout_memory = memory;
    return true;
fail:
    vkDestroyBuffer(vr->dev, buffer, NULL);
    return false;
}

/* Keep a single coherent readback buffer per scanout on devices without
 * host imports. Its transfers share the render pass submission and fence. */
bool aether_vulkan_bind_output(weston_renderbuffer_t renderbuffer,
                               uint64_t length) {
    struct vulkan_renderbuffer *rb = renderbuffer;
    if (import_framebuffer(rb, length))
        return true;
    struct vulkan_renderer *vr = get_renderer(rb->output->compositor);
    struct vulkan_output_state *vo = get_output_state(rb->output);
    create_buffer(vr, (VkDeviceSize)rb->stride * vo->fb_size.height,
                  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                  &rb->scanout, &rb->scanout_memory);
    VkResult result = vkMapMemory(vr->dev, rb->scanout_memory, 0, VK_WHOLE_SIZE,
                                  0, &rb->scanout_map);
    check_vk_success(result, "vkMapMemory");
    return false;
}

static void copy_to_scanout(VkCommandBuffer cmd,
                            struct vulkan_renderbuffer *rb) {
    struct vulkan_output_state *vo = get_output_state(rb->output);
    VkImage image = rb->image->image;
    transition_image_layout(
        cmd, image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_IGNORED,
        VK_QUEUE_FAMILY_IGNORED);

    int count;
    const pixman_box32_t *boxes =
        pixman_region32_rectangles(&rb->damage, &count);
    uint32_t bpp = vo->pixel_format->bpp;
    uint32_t pitch = rb->stride / (bpp / 8);
    for (int i = 0; i < count; ++i) {
        pixman_box32_t box =
            weston_matrix_transform_rect(&rb->output->matrix, boxes[i]);
        if (box.x2 <= box.x1 || box.y2 <= box.y1)
            continue;
        copy_sub_image_to_buffer(cmd, rb->scanout, image, pitch,
                                 vo->fb_size.height, pitch, bpp,
                                 vo->area.x + box.x1, vo->area.y + box.y1,
                                 box.x2 - box.x1, box.y2 - box.y1);
    }
    const VkBufferMemoryBarrier visible = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = rb->scanout,
        .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &visible, 0,
                         NULL);
    transition_image_layout(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_TRANSFER_READ_BIT,
                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
}

static void finish_scanout(struct vulkan_renderbuffer *rb) {
    if (!rb->scanout_map)
        return;
    struct vulkan_output_state *vo = get_output_state(rb->output);
    size_t pixel = vo->pixel_format->bpp / 8;
    int count;
    const pixman_box32_t *boxes =
        pixman_region32_rectangles(&rb->damage, &count);
    for (int i = 0; i < count; i++) {
        pixman_box32_t box =
            weston_matrix_transform_rect(&rb->output->matrix, boxes[i]);
        if (box.x2 <= box.x1 || box.y2 <= box.y1)
            continue;
        size_t bytes = (box.x2 - box.x1) * pixel;
        size_t offset = (size_t)(vo->area.y + box.y1) * rb->stride +
                        (vo->area.x + box.x1) * pixel;
        if (bytes == (size_t)rb->stride) {
            memcpy((uint8_t *)rb->buffer + offset,
                   (uint8_t *)rb->scanout_map + offset,
                   bytes * (box.y2 - box.y1));
            continue;
        }
        for (int y = box.y1; y < box.y2; ++y, offset += rb->stride)
            memcpy((uint8_t *)rb->buffer + offset,
                   (uint8_t *)rb->scanout_map + offset, bytes);
    }
}
