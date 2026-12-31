#ifndef AETHER_DISPLAY_DEVICE_H
#define AETHER_DISPLAY_DEVICE_H

#include <aether/display.h>
#include <aether/device.h>
#include <aether/syscall.h>
#include <stdbool.h>

struct display_rect {
    uint32_t x, y, width, height;
};

struct display_mode {
    bool enabled;
    uint32_t width, height;
};

struct display_renderer {
    uint32_t id, version, bytes;
    aether_handle_t description;
    size_t mapped;
};

struct display_device_info {
    struct aether_display_identity identity;
    struct display_renderer *renderers;
    size_t renderer_count;
    bool context_init;
    uint64_t host_visible;
    uint32_t outputs;
    uint32_t max_buffer_width, max_buffer_height;
    uint32_t max_stream_bytes;
    bool boot_framebuffer;
};

/* A successful submission completes exactly once from poll() or stop(),
 * including device failure. */
typedef void (*display_complete)(void *context, int result);

/* Device operations use resource IDs and shared memory, never bus packets. */
struct display_device_ops {
    int (*poll)(void *state);
    bool (*pending)(const void *state);
    void (*stop)(void *state);
    int (*boot_access)(void *state, bool enable);
    int (*mode)(void *state, uint32_t output, struct display_mode *mode);
    int64_t (*memory)(void *state, size_t size, bool contiguous);
    int (*create_2d)(void *state, uint32_t resource, uint32_t format,
                     uint32_t width, uint32_t height);
    int (*backing)(void *state, uint32_t resource, uint32_t context,
                   aether_handle_t memory, size_t size);
    int (*destroy)(void *state, uint32_t resource);
    int (*upload)(void *state, uint32_t resource,
                  const struct display_rect *rect, uint64_t offset,
                  display_complete complete, void *context);
    int (*scanout)(void *state, uint32_t output, uint32_t resource,
                   const struct display_rect *rect, display_complete complete,
                   void *context);
    int (*flush)(void *state, uint32_t resource,
                 const struct display_rect *rect, display_complete complete,
                 void *context);
    int (*context_create)(void *state, uint32_t context, uint32_t renderer);
    int (*context_destroy)(void *state, uint32_t context);
    int (*context_attach)(void *state, uint32_t context, uint32_t resource,
                          display_complete complete, void *argument);
    int (*create_3d)(void *state, uint32_t context, uint32_t resource,
                     const struct aether_display_resource *settings,
                     aether_handle_t memory, size_t size,
                     display_complete complete, void *argument);
    int (*transfer)(void *state, uint32_t resource,
                    const struct aether_display_transfer *settings,
                    uint32_t stride, uint32_t layer_stride,
                    display_complete complete, void *context);
    int (*submit)(void *state, uint32_t renderer_context,
                  aether_handle_t memory,
                  const struct aether_display_submit *settings,
                  display_complete complete, void *context);
    int (*allocate)(void *state, uint32_t context, uint32_t resource,
                    const struct aether_display_allocation *settings,
                    aether_handle_t *memory);
};

/* Backend state has its own allocation and lifetime. Adding a backend does
 * not change the service's state layout or expose private device headers. */
struct display_device {
    const struct display_device_ops *ops;
    void *state;
    struct display_device_info info;
};

int display_device_open(struct display_device *device,
                        aether_handle_t authority,
                        const struct aether_device_info *info);
int display_device_poll(struct display_device *device);
bool display_device_pending(const struct display_device *device);
void display_device_stop(struct display_device *device);
int display_device_boot_access(struct display_device *device, bool enable);
int display_device_mode(struct display_device *device, uint32_t output,
                        struct display_mode *mode);
int64_t display_device_memory(struct display_device *device, size_t size,
                              bool contiguous);
int display_device_create_2d(struct display_device *device, uint32_t resource,
                             uint32_t format, uint32_t width, uint32_t height);
int display_device_backing(struct display_device *device, uint32_t resource,
                           uint32_t context, aether_handle_t memory,
                           size_t size);
int display_device_destroy(struct display_device *device, uint32_t resource);
int display_device_upload(struct display_device *device, uint32_t resource,
                          const struct display_rect *rect, uint64_t offset,
                          display_complete complete, void *context);
int display_device_scanout(struct display_device *device, uint32_t output,
                           uint32_t resource, const struct display_rect *rect,
                           display_complete complete, void *context);
int display_device_flush(struct display_device *device, uint32_t resource,
                         const struct display_rect *rect,
                         display_complete complete, void *context);
int display_device_context_create(struct display_device *device,
                                  uint32_t context, uint32_t renderer);
int display_device_context_destroy(struct display_device *device,
                                   uint32_t context);
int display_device_context_attach(struct display_device *device,
                                  uint32_t context, uint32_t resource,
                                  display_complete complete, void *argument);
int display_device_create_3d(struct display_device *device, uint32_t context,
                             uint32_t resource,
                             const struct aether_display_resource *settings,
                             aether_handle_t memory, size_t size,
                             display_complete complete, void *argument);
int display_device_transfer(struct display_device *device, uint32_t resource,
                            const struct aether_display_transfer *settings,
                            uint32_t stride, uint32_t layer_stride,
                            display_complete complete, void *context);
int display_device_submit(struct display_device *device,
                          uint32_t renderer_context, aether_handle_t memory,
                          const struct aether_display_submit *settings,
                          display_complete complete, void *context);
int display_device_allocate(struct display_device *device, uint32_t context,
                            uint32_t resource,
                            const struct aether_display_allocation *settings,
                            aether_handle_t *memory);

#endif
