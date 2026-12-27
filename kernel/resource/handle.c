#include <kernel/handle.h>
#include <kernel/clone.h>
#include <kernel/heap.h>
#include <kernel/spinlock.h>

#define HANDLE_CHUNK_SLOTS 64

/* A handle places the slot index below the slot generation. A 32-bit register
 * splits the word there: 15 bits of index, the generation above it. */
#if UINTPTR_MAX > UINT32_MAX
#define HANDLE_INDEX_BITS 32
#define HANDLE_INDEX_MASK UINT32_MAX
#define HANDLE_MAX_GENERATION INT32_MAX
#else
#define HANDLE_INDEX_BITS 15
#define HANDLE_INDEX_MASK ((UINT32_C(1) << HANDLE_INDEX_BITS) - 1)
#define HANDLE_MAX_GENERATION UINT32_C(0x1ffff)
#endif

#define HANDLE_MAX_CHUNKS ((HANDLE_INDEX_MASK - 1U) / HANDLE_CHUNK_SLOTS + 1U)

struct handle_slot {
    struct resource *resource;
    struct handle_slot *free_next;
    struct handle_slot *edge_next;
    uint32_t generation;
    uint32_t rights;
    uint32_t index;
};

struct handle_chunk {
    struct handle_slot slots[HANDLE_CHUNK_SLOTS];
};

struct handle_space {
    struct resource resource;
    struct spinlock lock;
    struct handle_chunk **directory;
    struct handle_slot *free_head;
    struct handle_slot *edges;
    struct handle_space *walk_next;
    struct handle_space *visited_next;
    uint32_t chunk_count;
    uint32_t chunk_capacity;
    bool visited;
};

static struct spinlock graph_lock;

static bool graph_reaches(struct handle_space *start,
                          struct handle_space *target) {
    struct handle_space *work = start;
    struct handle_space *visited = start;
    start->visited = true;
    start->walk_next = NULL;
    start->visited_next = NULL;
    bool found = false;
    while (work != NULL && !found) {
        struct handle_space *space = work;
        work = space->walk_next;
        if (space == target) {
            found = true;
            break;
        }
        for (struct handle_slot *slot = space->edges; slot != NULL;
             slot = slot->edge_next) {
            struct handle_space *child = (struct handle_space *)slot->resource;
            if (!child->visited) {
                child->visited = true;
                child->walk_next = work;
                work = child;
                child->visited_next = visited;
                visited = child;
            }
        }
    }
    while (visited != NULL) {
        struct handle_space *space = visited;
        visited = space->visited_next;
        space->visited = false;
        space->walk_next = NULL;
        space->visited_next = NULL;
    }
    return found;
}

static struct handle_slot *lookup_slot(struct handle_space *space,
                                       aether_handle_t handle) {
    uint32_t encoded = (uint32_t)handle & HANDLE_INDEX_MASK;
    uint32_t generation = (uint32_t)(handle >> HANDLE_INDEX_BITS);
    if (UNLIKELY(encoded == 0 || generation == 0 ||
                 generation > HANDLE_MAX_GENERATION))
        return NULL;
    uint32_t index = encoded - 1;
    if (UNLIKELY(index / HANDLE_CHUNK_SLOTS >= space->chunk_count))
        return NULL;
    struct handle_slot *slot = &space->directory[index / HANDLE_CHUNK_SLOTS]
                                    ->slots[index % HANDLE_CHUNK_SLOTS];
    return slot->resource != NULL && slot->generation == generation ? slot
                                                                    : NULL;
}

static void space_destroy(struct resource *resource) {
    struct handle_space *space = (struct handle_space *)resource;
    uint64_t flags = spin_lock_irqsave(&graph_lock);
    space->edges = NULL;
    spin_unlock_irqrestore(&graph_lock, flags);
    for (uint32_t chunk = 0; chunk < space->chunk_count; ++chunk) {
        for (size_t index = 0; index < HANDLE_CHUNK_SLOTS; ++index) {
            struct resource *entry =
                space->directory[chunk]->slots[index].resource;
            if (entry != NULL)
                resource_capability_put(entry);
        }
        (void)heap_free(space->directory[chunk]);
    }
    (void)heap_free(space->directory);
}

static const struct resource_ops space_ops = {.destroy = space_destroy};

struct handle_space *handle_space_create(void) {
    struct handle_space *space = heap_alloc(sizeof(*space));
    if (space == NULL)
        return NULL;
    resource_init(&space->resource, AETHER_HANDLE_SPACE, &space_ops);
    return space;
}

struct resource *handle_space_resource(struct handle_space *space) {
    return &space->resource;
}

/* Chunks stay in place because free slots and graph edges point into them. */
static int reserve_chunks(struct handle_space *space, uint32_t count) {
    if (count <= space->chunk_capacity)
        return AETHER_OK;
    if (count > HANDLE_MAX_CHUNKS)
        return AETHER_LIMIT;
    uint32_t capacity = space->chunk_capacity * 2;
    if (capacity < count)
        capacity = count;
    if (capacity > HANDLE_MAX_CHUNKS)
        capacity = HANDLE_MAX_CHUNKS;
    struct handle_chunk **directory =
        heap_alloc((size_t)capacity * sizeof(*directory));
    if (directory == NULL)
        return AETHER_NO_MEMORY;
    if (space->directory != NULL) {
        memcpy(directory, space->directory,
               (size_t)space->chunk_count * sizeof(*directory));
        (void)heap_free(space->directory);
    }
    space->directory = directory;
    space->chunk_capacity = capacity;
    return AETHER_OK;
}

int handle_space_clone(struct handle_space *source,
                       struct handle_space *destination,
                       struct resource_clone *clone) {
    if (source == NULL || destination == NULL || clone == NULL ||
        source == destination)
        return AETHER_INVALID;
    if (destination->chunk_count != 0)
        return AETHER_EXISTS;
    int result =
        resource_clone_bind(clone, &source->resource, &destination->resource);
    if (result != AETHER_OK)
        return result;
    uint64_t flags = spin_lock_irqsave(&source->lock);
    result = reserve_chunks(destination, source->chunk_count);
    for (uint32_t chunk = 0; chunk < source->chunk_count && result == AETHER_OK;
         ++chunk) {
        struct handle_chunk *copy = heap_alloc(sizeof(*copy));
        if (copy == NULL) {
            result = AETHER_NO_MEMORY;
            break;
        }
        destination->directory[destination->chunk_count++] = copy;
        for (size_t index = 0; index < HANDLE_CHUNK_SLOTS; ++index) {
            const struct handle_slot *original =
                &source->directory[chunk]->slots[index];
            struct handle_slot *slot = &copy->slots[index];
            slot->index = original->index;
            slot->generation = original->generation;
            slot->rights = original->rights;
            if (original->resource != NULL) {
                if (!resource_capability_get(original->resource)) {
                    result = AETHER_CLOSED;
                    break;
                }
                slot->resource = original->resource;
            }
        }
    }
    if (result == AETHER_OK) {
        struct handle_slot **link = &destination->free_head;
        for (const struct handle_slot *free = source->free_head; free != NULL;
             free = free->free_next) {
            struct handle_slot *slot =
                &destination->directory[free->index / HANDLE_CHUNK_SLOTS]
                     ->slots[free->index % HANDLE_CHUNK_SLOTS];
            *link = slot;
            link = &slot->free_next;
        }
    }
    spin_unlock_irqrestore(&source->lock, flags);
    for (uint32_t chunk = 0;
         chunk < destination->chunk_count && result == AETHER_OK; ++chunk) {
        for (size_t index = 0; index < HANDLE_CHUNK_SLOTS; ++index) {
            struct handle_slot *slot =
                &destination->directory[chunk]->slots[index];
            struct resource *original = slot->resource;
            if (original == NULL)
                continue;
            struct resource *replacement;
            result = resource_clone_resolve(clone, original, &replacement);
            if (result != AETHER_OK)
                break;
            bool edge = replacement->type == AETHER_HANDLE_SPACE;
            uint64_t graph_flags = edge ? spin_lock_irqsave(&graph_lock) : 0;
            if (edge &&
                graph_reaches((struct handle_space *)replacement, destination))
                result = AETHER_CYCLE;
            if (result == AETHER_OK && replacement != original &&
                !resource_capability_get(replacement))
                result = AETHER_CLOSED;
            if (result == AETHER_OK) {
                slot->resource = replacement;
                if (edge) {
                    slot->edge_next = destination->edges;
                    destination->edges = slot;
                }
            }
            if (edge)
                spin_unlock_irqrestore(&graph_lock, graph_flags);
            if (result != AETHER_OK)
                break;
            if (replacement != original)
                resource_capability_put(original);
        }
    }
    return result;
}

int handle_install(struct handle_space *space, struct resource *resource,
                   uint32_t rights, aether_handle_t *handle) {
    if (handle == NULL || (rights & ~(uint32_t)AETHER_RIGHT_ALL) != 0)
        return AETHER_INVALID;
    bool edge = resource->type == AETHER_HANDLE_SPACE;
    uint64_t graph_flags = edge ? spin_lock_irqsave(&graph_lock) : 0;
    int result = AETHER_OK;
    if (edge && graph_reaches((struct handle_space *)resource, space)) {
        spin_unlock_irqrestore(&graph_lock, graph_flags);
        return AETHER_CYCLE;
    }
    uint64_t flags = spin_lock_irqsave(&space->lock);
    if (space->free_head == NULL) {
        result = reserve_chunks(space, space->chunk_count + 1);
        if (result != AETHER_OK)
            goto unlock;
        struct handle_chunk *chunk = heap_alloc(sizeof(*chunk));
        if (chunk == NULL) {
            result = AETHER_NO_MEMORY;
            goto unlock;
        }
        space->directory[space->chunk_count] = chunk;
        for (size_t index = 0; index < HANDLE_CHUNK_SLOTS; ++index) {
            struct handle_slot *slot = &chunk->slots[index];
            slot->generation = 1;
            slot->index =
                space->chunk_count * HANDLE_CHUNK_SLOTS + (uint32_t)index;
            if (slot->index < HANDLE_INDEX_MASK) {
                slot->free_next = space->free_head;
                space->free_head = slot;
            }
        }
        ++space->chunk_count;
    }
    if (!resource_capability_get(resource)) {
        result = AETHER_CLOSED;
        goto unlock;
    }
    struct handle_slot *slot = space->free_head;
    space->free_head = slot->free_next;
    slot->resource = resource;
    slot->rights = rights;
    if (edge) {
        slot->edge_next = space->edges;
        space->edges = slot;
    }
    *handle = ((uint64_t)(slot->generation & HANDLE_MAX_GENERATION)
               << HANDLE_INDEX_BITS) |
              ((uint64_t)slot->index + 1);
unlock:
    spin_unlock_irqrestore(&space->lock, flags);
    if (edge)
        spin_unlock_irqrestore(&graph_lock, graph_flags);
    return result;
}

static int lookup_locked(struct handle_space *space, aether_handle_t handle,
                         enum aether_resource_type type, uint32_t required,
                         struct resource **resource) {
    struct handle_slot *slot = lookup_slot(space, handle);
    int result = AETHER_BAD_HANDLE;
    if (LIKELY(slot != NULL)) {
        if (UNLIKELY((slot->rights & required) != required))
            result = AETHER_DENIED;
        else if (UNLIKELY(type != AETHER_RESOURCE_ANY &&
                          slot->resource->type != type))
            result = AETHER_WRONG_TYPE;
        else if (UNLIKELY(!resource_get(slot->resource)))
            result = AETHER_CLOSED;
        else {
            *resource = slot->resource;
            result = AETHER_OK;
        }
    }
    return result;
}

int handle_lookup(struct handle_space *space, aether_handle_t handle,
                  enum aether_resource_type type, uint32_t required,
                  struct resource **resource) {
    if (resource == NULL || (required & ~(uint32_t)AETHER_RIGHT_ALL) != 0)
        return AETHER_INVALID;
    *resource = NULL;
    uint64_t flags = spin_lock_irqsave(&space->lock);
    int result = lookup_locked(space, handle, type, required, resource);
    spin_unlock_irqrestore(&space->lock, flags);
    return result;
}

int handle_lookup_many(struct handle_space *space, struct handle_query *queries,
                       size_t count) {
    if (count == 0)
        return AETHER_OK;
    if (count != 0 && queries == NULL)
        return AETHER_INVALID;
    for (size_t index = 0; index < count; ++index)
        queries[index].resource = NULL;
    for (size_t index = 0; index < count; ++index)
        if ((queries[index].rights & ~(uint32_t)AETHER_RIGHT_ALL) != 0)
            return AETHER_INVALID;
    uint64_t flags = spin_lock_irqsave(&space->lock);
    int result = AETHER_OK;
    size_t held = 0;
    for (; held < count; ++held) {
        struct handle_query *query = &queries[held];
        result = lookup_locked(space, query->handle, query->type, query->rights,
                               &query->resource);
        if (result != AETHER_OK)
            break;
    }
    spin_unlock_irqrestore(&space->lock, flags);
    if (result != AETHER_OK) {
        for (size_t index = 0; index < held; ++index) {
            resource_put(queries[index].resource);
            queries[index].resource = NULL;
        }
    }
    return result;
}

int handle_close(struct handle_space *space, aether_handle_t handle) {
    uint64_t flags = spin_lock_irqsave(&space->lock);
    struct handle_slot *slot = lookup_slot(space, handle);
    if (slot == NULL) {
        spin_unlock_irqrestore(&space->lock, flags);
        return AETHER_BAD_HANDLE;
    }
    bool edge = slot->resource->type == AETHER_HANDLE_SPACE;
    uint64_t graph_flags = 0;
    if (edge) {
        spin_unlock_irqrestore(&space->lock, flags);
        graph_flags = spin_lock_irqsave(&graph_lock);
        flags = spin_lock_irqsave(&space->lock);
        slot = lookup_slot(space, handle);
        if (slot == NULL) {
            spin_unlock_irqrestore(&space->lock, flags);
            spin_unlock_irqrestore(&graph_lock, graph_flags);
            return AETHER_BAD_HANDLE;
        }
        struct handle_slot **link = &space->edges;
        while (*link != slot)
            link = &(*link)->edge_next;
        *link = slot->edge_next;
        slot->edge_next = NULL;
    }
    struct resource *resource = slot->resource;
    slot->resource = NULL;
    slot->rights = 0;
    if (slot->generation < HANDLE_MAX_GENERATION) {
        ++slot->generation;
        slot->free_next = space->free_head;
        space->free_head = slot;
    }
    spin_unlock_irqrestore(&space->lock, flags);
    if (edge)
        spin_unlock_irqrestore(&graph_lock, graph_flags);
    resource_capability_put(resource);
    return AETHER_OK;
}

int handle_duplicate(struct handle_space *source, aether_handle_t handle,
                     struct handle_space *destination, uint32_t rights,
                     aether_handle_t *duplicate) {
    uint32_t required =
        rights | (source == destination ? AETHER_RIGHT_DUPLICATE
                                        : AETHER_RIGHT_TRANSFER);
    struct resource *resource;
    int result =
        handle_lookup(source, handle, AETHER_RESOURCE_ANY, required, &resource);
    if (result != AETHER_OK)
        return result;
    result = handle_install(destination, resource, rights, duplicate);
    resource_put(resource);
    return result;
}
