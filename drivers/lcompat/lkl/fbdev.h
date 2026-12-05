#pragma once
#include <aether/types.h>

int lcompat_fbdev_console(aether_handle_t session, uint32_t op,
                          const uint64_t *args, uint64_t *out,
                          aether_handle_t *memory);
