#ifndef KERNEL_HANDLE_H
#define KERNEL_HANDLE_H

#include <kernel/resource.h>

struct handle_space;
struct resource_clone;

struct handle_query {
    aether_handle_t handle;
    enum aether_resource_type type;
    uint32_t rights;
    struct resource *resource;
};

struct handle_space *handle_space_create(void);
int handle_space_clone(struct handle_space *source,
                       struct handle_space *destination,
                       struct resource_clone *clone);
struct resource *handle_space_resource(struct handle_space *space);
int handle_install(struct handle_space *space, struct resource *resource,
                   uint32_t rights, aether_handle_t *handle);
int handle_lookup(struct handle_space *space, aether_handle_t handle,
                  enum aether_resource_type type, uint32_t required,
                  struct resource **resource);
int handle_lookup_many(struct handle_space *space, struct handle_query *queries,
                       size_t count);
int handle_close(struct handle_space *space, aether_handle_t handle);
int handle_duplicate(struct handle_space *source, aether_handle_t handle,
                     struct handle_space *destination, uint32_t rights,
                     aether_handle_t *duplicate);

#endif
