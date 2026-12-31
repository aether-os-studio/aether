#ifndef LIBSYS_LINK_H
#define LIBSYS_LINK_H
#include <aether/image.h>
#include <aether/process.h>

int image_install_memory(aether_handle_t space, uint64_t address, size_t length,
                         uint32_t protections, const void *data,
                         size_t data_size, size_t prefix,
                         const struct aether_image_source *source);
int image_link(aether_handle_t space, struct aether_image *image,
               uint64_t limit, const struct aether_image_source *source,
               uintptr_t *modules);
#endif
