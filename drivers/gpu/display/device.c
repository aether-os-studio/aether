#include "device.h"
#include <aether/string.h>

#ifdef AETHER_SIMPLE_DISPLAY
#include <gpu/simple/device.h>
#else
#include <gpu/virtio-gpu/device.h>
#endif

int display_device_open(struct display_device *device,
                        aether_handle_t authority,
                        const struct aether_device_info *info) {
    if (device == NULL || info == NULL)
        return AETHER_INVALID;
    memset(device, 0, sizeof(*device));
    typedef int (*backend_open)(struct display_device *, aether_handle_t,
                                const struct aether_device_info *);
#ifdef AETHER_SIMPLE_DISPLAY
    static const backend_open backends[] = {simple_display_open};
#else
    static const backend_open backends[] = {virtio_display_open};
#endif
    for (size_t index = 0; index < sizeof(backends) / sizeof(backends[0]);
         ++index) {
        int result = backends[index](device, authority, info);
        if (result != AETHER_NOT_FOUND)
            return result;
    }
    return AETHER_NOT_FOUND;
}

bool display_device_pending(const struct display_device *device) {
    return device != NULL && device->ops != NULL &&
           device->ops->pending(device->state);
}

void display_device_stop(struct display_device *device) {
    if (device != NULL && device->ops != NULL) {
        device->ops->stop(device->state);
        memset(device, 0, sizeof(*device));
    }
}

int display_device_boot_access(struct display_device *device, bool enable) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->boot_access == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->boot_access(device->state, enable);
}

int display_device_poll(struct display_device *device) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->poll == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->poll(device->state);
}

int display_device_mode(struct display_device *device, uint32_t output,
                        struct display_mode *mode) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->mode == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->mode(device->state, output, mode);
}

int64_t display_device_memory(struct display_device *device, size_t size,
                              bool contiguous) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->memory == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->memory(device->state, size, contiguous);
}

int display_device_create_2d(struct display_device *device, uint32_t resource,
                             uint32_t format, uint32_t width, uint32_t height) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->create_2d == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->create_2d(device->state, resource, format, width,
                                  height);
}

int display_device_backing(struct display_device *device, uint32_t resource,
                           uint32_t context, aether_handle_t memory,
                           size_t size) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->backing == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->backing(device->state, resource, context, memory, size);
}

int display_device_destroy(struct display_device *device, uint32_t resource) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->destroy == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->destroy(device->state, resource);
}

int display_device_upload(struct display_device *device, uint32_t resource,
                          const struct display_rect *rect, uint64_t offset,
                          display_complete complete, void *context) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->upload == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->upload(device->state, resource, rect, offset, complete,
                               context);
}

int display_device_scanout(struct display_device *device, uint32_t output,
                           uint32_t resource, const struct display_rect *rect,
                           display_complete complete, void *context) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->scanout == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->scanout(device->state, output, resource, rect, complete,
                                context);
}

int display_device_flush(struct display_device *device, uint32_t resource,
                         const struct display_rect *rect,
                         display_complete complete, void *context) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->flush == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->flush(device->state, resource, rect, complete, context);
}

int display_device_context_create(struct display_device *device,
                                  uint32_t context, uint32_t renderer) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->context_create == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->context_create(device->state, context, renderer);
}

int display_device_context_destroy(struct display_device *device,
                                   uint32_t context) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->context_destroy == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->context_destroy(device->state, context);
}

int display_device_context_attach(struct display_device *device,
                                  uint32_t context, uint32_t resource,
                                  display_complete complete, void *argument) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->context_attach == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->context_attach(device->state, context, resource,
                                       complete, argument);
}

int display_device_create_3d(struct display_device *device, uint32_t context,
                             uint32_t resource,
                             const struct aether_display_resource *settings,
                             aether_handle_t memory, size_t size,
                             display_complete complete, void *argument) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->create_3d == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->create_3d(device->state, context, resource, settings,
                                  memory, size, complete, argument);
}

int display_device_transfer(struct display_device *device, uint32_t resource,
                            const struct aether_display_transfer *settings,
                            uint32_t stride, uint32_t layer_stride,
                            display_complete complete, void *context) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->transfer == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->transfer(device->state, resource, settings, stride,
                                 layer_stride, complete, context);
}

int display_device_submit(struct display_device *device,
                          uint32_t renderer_context, aether_handle_t memory,
                          const struct aether_display_submit *settings,
                          display_complete complete, void *context) {
    if (device == NULL || device->ops == NULL)
        return AETHER_CLOSED;
    if (device->ops->submit == NULL)
        return AETHER_NOT_SUPPORTED;
    return device->ops->submit(device->state, renderer_context, memory,
                               settings, complete, context);
}

int display_device_allocate(struct display_device *device, uint32_t context,
                            uint32_t resource,
                            const struct aether_display_allocation *settings,
                            aether_handle_t *memory) {
    if (!device || !device->ops)
        return AETHER_CLOSED;
    if (!device->ops->allocate)
        return AETHER_NOT_SUPPORTED;
    return device->ops->allocate(device->state, context, resource, settings,
                                 memory);
}
