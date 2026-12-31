#ifndef AETHER_DRM_DISPLAY_H
#define AETHER_DRM_DISPLAY_H
#include <aether/display.h>

struct drm_display_ops {
    int (*start)(void (*entry)(void *), void *argument);
    uint32_t (*hold)(aether_handle_t memory);
    void (*release)(uint32_t lease);
    int (*framebuffer)(aether_handle_t session, uint32_t role, uint32_t op,
                       const uint64_t *args, uint64_t *out,
                       aether_handle_t *memory);
};
int drm_display_publish(aether_handle_t bus,
                        const struct aether_display_identity *identity,
                        const struct drm_display_ops *ops, uint32_t *number);
/* Allow identity requests after the DRM character devices can be opened. */
void drm_display_ready(void);
#endif
