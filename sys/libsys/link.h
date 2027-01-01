#ifndef LIBSYS_LINK_H
#define LIBSYS_LINK_H
#include <aether/image.h>
#include <aether/process.h>
#include <stdbool.h>

struct aether_stack_layout;

int image_install_memory(aether_handle_t space, uint64_t address, size_t length,
                         uint32_t protections, const void *data,
                         size_t data_size, size_t prefix,
                         const struct aether_image_source *source);
int image_install_reserved(uint64_t address, size_t length,
                           uint32_t protections, const void *data,
                           size_t data_size, size_t prefix,
                           const struct aether_image_source *source);
int image_map_segment(aether_handle_t space, uint64_t address,
                      aether_handle_t memory, size_t length,
                      uint32_t protections, bool replace);
int image_link(aether_handle_t space, struct aether_image *image,
               uint64_t limit, const struct aether_image_source *source,
               uintptr_t *modules, uintptr_t *link_map);
int initial_stack_with_link_map(void *buffer, size_t capacity, uint64_t top,
                                const char *path,
                                const struct aether_spawn_options *options,
                                uint64_t bootstrap, uintptr_t modules,
                                uintptr_t link_map,
                                struct aether_stack_layout *layout);
#endif
