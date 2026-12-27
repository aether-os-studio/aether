#ifndef DEVICE_INTERNAL_H
#define DEVICE_INTERNAL_H
#include <aether/libdevice.h>
#include <aether/syscall.h>

int device_lane_map(struct device_lane **lanes, uint32_t key,
                    enum device_direction direction, bool client,
                    size_t capacity, aether_handle_t handle);
void device_lane_remove(struct device_lane **lanes, uint32_t key);
void device_lanes_close(struct device_lane **lanes);
int device_lane_size(enum device_direction direction, size_t minimum,
                     size_t *capacity, size_t *mapped);
static inline void device_drop(aether_handle_t handle) {
    if (handle)
        (void)aether_destroy_handle(handle);
}
#endif
