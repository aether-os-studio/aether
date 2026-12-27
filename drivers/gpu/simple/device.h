#ifndef AETHER_SIMPLE_DISPLAY_H
#define AETHER_SIMPLE_DISPLAY_H

#include <gpu/display/device.h>

int simple_display_open(struct display_device *device,
                        aether_handle_t authority,
                        const struct aether_device_info *info);

#endif
