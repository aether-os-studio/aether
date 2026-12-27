#ifndef KERNEL_CLONE_H
#define KERNEL_CLONE_H

#include <kernel/resource.h>

#define RESOURCE_CLONE_BUCKETS 64U

struct resource_clone_entry;

struct resource_clone {
    struct resource_clone_entry *buckets[RESOURCE_CLONE_BUCKETS];
};

int resource_clone_bind(struct resource_clone *clone, struct resource *source,
                        struct resource *replacement);
int resource_clone_resolve(struct resource_clone *clone,
                           struct resource *source,
                           struct resource **replacement);
void resource_clone_dispose(struct resource_clone *clone);

#endif
