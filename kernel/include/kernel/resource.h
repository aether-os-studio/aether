#ifndef KERNEL_RESOURCE_H
#define KERNEL_RESOURCE_H

#include <aether/types.h>
#include <kernel/base.h>
#include <stdatomic.h>

struct resource;

struct resource_ops {
    void (*last_capability)(struct resource *resource);
    void (*destroy)(struct resource *resource);
};

struct resource {
    atomic_uint references;
    atomic_uint capabilities;
    enum aether_resource_type type;
    const struct resource_ops *ops;
    struct resource *retired_next;
};

void resource_init(struct resource *resource, enum aether_resource_type type,
                   const struct resource_ops *ops);
bool resource_get(struct resource *resource);
bool resource_get_many(struct resource *resource, unsigned int count);
void resource_put(struct resource *resource);
void resource_put_many(struct resource *resource, unsigned int count);
bool resource_capability_get(struct resource *resource);
bool resource_has_capabilities(const struct resource *resource);
void resource_capability_put(struct resource *resource);
size_t resource_reap(size_t budget);

#endif
