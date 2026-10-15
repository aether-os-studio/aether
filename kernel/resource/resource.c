#include <kernel/resource.h>
#include <kernel/heap.h>
#include <kernel/spinlock.h>

#define CAPABILITY_CLOSED (1U << 31)
#define CAPABILITY_LIMIT (CAPABILITY_CLOSED - 1)

static struct spinlock retired_lock;
static struct resource *retired_head;
static struct resource *retired_tail;

void resource_init(struct resource *resource, enum aether_resource_type type,
                   const struct resource_ops *ops) {
    atomic_init(&resource->references, 1);
    atomic_init(&resource->capabilities, 0);
    resource->type = type;
    resource->ops = ops;
    resource->retired_next = NULL;
}

bool resource_get_many(struct resource *resource, unsigned int count) {
    unsigned int current =
        atomic_load_explicit(&resource->references, memory_order_relaxed);
    do {
        if (UNLIKELY(current == 0 || count > UINT32_MAX - current))
            return false;
    } while (!atomic_compare_exchange_weak_explicit(
        &resource->references, &current, current + count, memory_order_acquire,
        memory_order_relaxed));
    return true;
}

bool resource_get(struct resource *resource) {
    return resource_get_many(resource, 1);
}

void resource_put_many(struct resource *resource, unsigned int count) {
    if (count == 0)
        return;
    unsigned int previous = atomic_fetch_sub_explicit(
        &resource->references, count, memory_order_acq_rel);
    if (LIKELY(previous != count))
        return;
    uint64_t flags = spin_lock_irqsave(&retired_lock);
    if (retired_tail != NULL)
        retired_tail->retired_next = resource;
    else
        retired_head = resource;
    retired_tail = resource;
    spin_unlock_irqrestore(&retired_lock, flags);
}

void resource_put(struct resource *resource) { resource_put_many(resource, 1); }

bool resource_capability_get(struct resource *resource) {
    if (!resource_get(resource))
        return false;
    unsigned int current =
        atomic_load_explicit(&resource->capabilities, memory_order_relaxed);
    do {
        if (current >= CAPABILITY_LIMIT) {
            resource_put(resource);
            return false;
        }
    } while (!atomic_compare_exchange_weak_explicit(
        &resource->capabilities, &current, current + 1, memory_order_acq_rel,
        memory_order_relaxed));
    return true;
}

bool resource_has_capabilities(const struct resource *resource) {
    unsigned int count =
        atomic_load_explicit(&resource->capabilities, memory_order_acquire);
    return count != 0 && count < CAPABILITY_CLOSED;
}

void resource_capability_put(struct resource *resource) {
    unsigned int current =
        atomic_load_explicit(&resource->capabilities, memory_order_relaxed);
    unsigned int replacement;
    do {
        replacement = current == 1 ? CAPABILITY_CLOSED : current - 1;
    } while (!atomic_compare_exchange_weak_explicit(
        &resource->capabilities, &current, replacement, memory_order_acq_rel,
        memory_order_relaxed));
    if (replacement == CAPABILITY_CLOSED &&
        resource->ops->last_capability != NULL)
        resource->ops->last_capability(resource);
    resource_put(resource);
}

size_t resource_reap(size_t budget) {
    size_t reaped = 0;
    while (reaped < budget) {
        uint64_t flags = spin_lock_irqsave(&retired_lock);
        struct resource *resource = retired_head;
        if (resource != NULL) {
            retired_head = resource->retired_next;
            if (retired_head == NULL)
                retired_tail = NULL;
        }
        spin_unlock_irqrestore(&retired_lock, flags);
        if (resource == NULL)
            break;
        resource->ops->destroy(resource);
        (void)heap_free(resource);
        ++reaped;
    }
    return reaped;
}
