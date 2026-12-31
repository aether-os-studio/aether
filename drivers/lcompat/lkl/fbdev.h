#pragma once
#include <aether/types.h>

void lcompat_fbdev_set_drm_minor(unsigned int minor);
int lcompat_fbdev_request(aether_handle_t session, uint32_t role, uint32_t op,
                          const uint64_t *args, uint64_t *out,
                          aether_handle_t *memory);
