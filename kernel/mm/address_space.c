#include <kernel/address_space.h>
#include <kernel/clone.h>
#include <kernel/heap.h>
#include <kernel/page.h>
#include <kernel/spinlock.h>

/* The length a caller rounds its mappings to, against the one the page tables
 * here are actually laid out in. */
_Static_assert(AETHER_PAGE_SIZE == PAGE_SIZE, "the ABI's page size is the "
                                              "one this architecture maps in");

#define MAP_BATCH 32
#define UNMAP_BATCH 32
#define COPY_LOCKED_LIMIT 256

struct mapping_owner {
    struct memory *memory;
    uint64_t offset : 58;
    uint64_t protections : 3;
    uint64_t maximum : 3;
};

_Static_assert(sizeof(struct mapping_owner) == 16, "compact mapping records");

struct page_table_node {
    arch_pte_t *table;
    struct page_table_node *parent;
    union {
        struct page_table_node **children;
        struct mapping_owner *owners;
        void *slots;
    };
    uint32_t users;
    uint16_t populated;
    uint16_t parent_index;
    unsigned int level;
    uint64_t memories;
};

struct address_space {
    struct resource resource;
    struct spinlock tree_lock;
    struct spinlock range_lock;
    struct page_cursor *ranges;
    struct page_table_node *root;
    uint16_t asid;
    struct address_space *next;
};

/* Only COW sharing/replacement walks this registry. Resident accesses use the
 * usual per-space locks. Entries stay live until all alias TLBs are flushed. */
static struct address_space *spaces;
static struct spinlock spaces_lock;

static arch_pte_t memory_entry(struct memory *memory, size_t index,
                               uint32_t protections) {
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    void *page = memory_page_peek(memory, index);
    protections = memory_page_protections(memory, index, protections);
    arch_pte_t entry = 0;
    if (page != NULL && protections != 0) {
        if ((protections & AETHER_PROT_EXECUTE) != 0)
            arch_user_sync_code(page);
        entry = memory->kind == MEMORY_DEVICE
                    ? arch_pt_device_page(page, protections)
                    : arch_pt_page(page, protections);
    }
    spin_unlock_irqrestore(&memory->lock, flags);
    return entry;
}

/* A conservative subtree filter avoids walking unrelated mappings on each
 * COW write. Bits are never cleared: stale bits cost a scan, never an alias. */
static uint64_t memory_filter(const struct memory *memory) {
    uintptr_t value = (uintptr_t)memory >> 4;
    value ^= value >> 17;
    value *= (uintptr_t)UINT64_C(0x9e3779b97f4a7c15);
    /* The filter has 64 bits on every width, so index it with the hash's top
     * bits rather than the ones a 64-bit pointer happens to have. */
    return UINT64_C(1) << (value >> (sizeof(value) * 8 - 6));
}

static void node_remember(struct page_table_node *node,
                          const struct memory *memory) {
    uint64_t filter = memory_filter(memory);
    while (node != NULL) {
        node->memories |= filter;
        node = node->parent;
    }
}

struct refresh_range {
    uint64_t first;
    uint64_t end;
};

/* Visit one leaf per hold, so a COW snapshot cannot monopolize the tree lock.
 */
static bool refresh_subtree(struct page_table_node *node, uint64_t base,
                            uint64_t start, struct memory *memory, size_t first,
                            size_t count, struct refresh_range *changed,
                            uint64_t *resume) {
    if ((node->memories & memory_filter(memory)) == 0)
        return false;
    uint64_t span = arch_pt_span(node->level);
    size_t begin = start > base ? (size_t)((start - base) / span) : 0;
    for (size_t index = begin; index < ARCH_PT_ENTRIES; ++index) {
        uint64_t address = base + index * span;
        if (node->level + 1 != ARCH_PT_LEVELS) {
            if (node->children[index] != NULL &&
                refresh_subtree(node->children[index], address, start, memory,
                                first, count, changed, resume))
                return true;
            continue;
        }
        struct mapping_owner owner = node->owners[index];
        size_t page = (size_t)(owner.offset / PAGE_SIZE);
        if (owner.memory != memory || node->table[index] == 0 || page < first ||
            page - first >= count)
            continue;
        arch_pte_t entry = memory_entry(memory, page, owner.protections);
        if (node->table[index] != entry) {
            arch_pt_store(&node->table[index], entry);
            changed->first = MIN(changed->first, address);
            changed->end = MAX(changed->end, address + PAGE_SIZE);
        }
    }
    if (node->level + 1 != ARCH_PT_LEVELS)
        return false;
    *resume = base + ARCH_PT_ENTRIES * span;
    return true;
}

/* Retain one registry member at a time. Remote TLB shootdowns must run with
 * neither registry nor tree lock held: another CPU may be waiting for either
 * lock with interrupts disabled, and must be free to acknowledge the IPI. */
static struct address_space *next_space(struct address_space *previous) {
    uint64_t flags = spin_lock_irqsave(&spaces_lock);
    struct address_space *space = previous != NULL ? previous->next : spaces;
    while (space != NULL && !resource_get(&space->resource))
        space = space->next;
    spin_unlock_irqrestore(&spaces_lock, flags);
    return space;
}

void address_space_memory_refresh(struct memory *memory, size_t first,
                                  size_t count) {
    if (count == 0)
        count = memory->size / PAGE_SIZE;
    struct address_space *space = next_space(NULL);
    while (space != NULL) {
        struct refresh_range changed = {.first = USER_LIMIT};
        uint64_t resume = 0;
        bool visited;
        do {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            visited = refresh_subtree(space->root, 0, resume, memory, first,
                                      count, &changed, &resume);
            spin_unlock_irqrestore(&space->tree_lock, flags);
        } while (visited && resume < USER_LIMIT);
        if (changed.end != 0)
            arch_user_invalidate(space->asid, changed.first,
                                 changed.end - changed.first);
        struct address_space *next = next_space(space);
        resource_put(&space->resource);
        space = next;
    }
}

static struct page_table_node *node_create(unsigned int level) {
    struct page_table_node *node = heap_alloc(sizeof(*node));
    if (node == NULL)
        return NULL;
    node->table = page_alloc(0);
    if (node->table == NULL) {
        (void)heap_free(node);
        return NULL;
    }
    size_t bytes = ARCH_PT_ENTRIES * (level + 1 == ARCH_PT_LEVELS
                                          ? sizeof(struct mapping_owner)
                                          : sizeof(struct page_table_node *));
    unsigned int order = 0;
    while (((size_t)PAGE_SIZE << order) < bytes)
        ++order;
    node->slots = page_alloc(order);
    if (node->slots == NULL) {
        (void)page_free(node->table);
        (void)heap_free(node);
        return NULL;
    }
    node->level = level;
    return node;
}

static void node_free(struct page_table_node *node) {
    (void)page_free(node->slots);
    (void)page_free(node->table);
    (void)heap_free(node);
}

static void release_path(struct page_cursor *cursor, unsigned int first) {
    for (unsigned int level = ARCH_PT_LEVELS; level > first;) {
        --level;
        struct page_table_node *node = cursor->path[level];
        if (node == NULL)
            continue;
        cursor->path[level] = NULL;
        --node->users;
        if (node->users == 0 && node->populated == 0 && node->parent != NULL) {
            struct page_table_node *parent = node->parent;
            parent->children[node->parent_index] = NULL;
            arch_pt_store(&parent->table[node->parent_index], 0);
            --parent->populated;
            /* Detached tables remain allocated until an unlocked shootdown. */
            node->parent = cursor->retired;
            cursor->retired = node;
        }
    }
}

static struct page_table_node *cursor_seek(struct page_cursor *cursor,
                                           uint64_t address, bool create) {
    uint64_t leaf_span = arch_pt_span(ARCH_PT_LEVELS - 2);
    if (cursor->path[ARCH_PT_LEVELS - 1] != NULL &&
        ALIGN_DOWN(address, leaf_span) ==
            ALIGN_DOWN(cursor->position, leaf_span)) {
        cursor->position = address;
        return cursor->path[ARCH_PT_LEVELS - 1];
    }
    release_path(cursor, 1);
    cursor->position = address;
    struct page_table_node *node = cursor->path[0];
    for (unsigned int level = 1; level < ARCH_PT_LEVELS; ++level) {
        size_t index = arch_pt_index(address, level - 1);
        struct page_table_node *child = node->children[index];
        if (child == NULL) {
            if (!create)
                return NULL;
            child = node_create(level);
            if (child == NULL)
                return NULL;
            child->parent = node;
            child->parent_index = (uint16_t)index;
            node->children[index] = child;
            ++node->populated;
            arch_pt_store(&node->table[index], arch_pt_table(child->table));
        }
        ++child->users;
        cursor->path[level] = child;
        node = child;
    }
    return node;
}

int page_cursor_open(struct page_cursor *cursor, struct address_space *space,
                     uint64_t start, uint64_t length) {
    if (cursor == NULL || length == 0 || start < PAGE_SIZE ||
        !range_valid(start, length, USER_LIMIT))
        return AETHER_INVALID;
    memset(cursor, 0, sizeof(*cursor));
    if (!resource_get(&space->resource))
        return AETHER_CLOSED;
    cursor->space = space;
    cursor->start = ALIGN_DOWN(start, PAGE_SIZE);
    cursor->end = ALIGN_UP(start + length, PAGE_SIZE);
    cursor->position = cursor->start;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&space->range_lock);
        bool conflict = false;
        for (struct page_cursor *held = space->ranges; held != NULL;
             held = held->next) {
            if (cursor->start < held->end && held->start < cursor->end) {
                conflict = true;
                break;
            }
        }
        if (!conflict) {
            cursor->next = space->ranges;
            space->ranges = cursor;
            spin_unlock_irqrestore(&space->range_lock, flags);
            break;
        }
        spin_unlock_irqrestore(&space->range_lock, flags);
        arch_relax();
    }
    uint64_t flags = spin_lock_irqsave(&space->tree_lock);
    cursor->path[0] = space->root;
    ++space->root->users;
    spin_unlock_irqrestore(&space->tree_lock, flags);
    return AETHER_OK;
}

void page_cursor_close(struct page_cursor *cursor) {
    struct address_space *space = cursor->space;
    uint64_t flags = spin_lock_irqsave(&space->tree_lock);
    release_path(cursor, 0);
    spin_unlock_irqrestore(&space->tree_lock, flags);
    if (cursor->retired != NULL)
        arch_user_invalidate(space->asid, 0, USER_LIMIT);
    while (cursor->retired != NULL) {
        struct page_table_node *node = cursor->retired;
        cursor->retired = node->parent;
        node_free(node);
    }
    flags = spin_lock_irqsave(&space->range_lock);
    struct page_cursor **link = &space->ranges;
    while (*link != cursor)
        link = &(*link)->next;
    *link = cursor->next;
    spin_unlock_irqrestore(&space->range_lock, flags);
    resource_put(&space->resource);
    cursor->space = NULL;
}

static int cursor_mapping(struct page_cursor *cursor, uint64_t address,
                          struct page_mapping *mapping, bool pin) {
    if (mapping == NULL || address < cursor->start || address >= cursor->end)
        return AETHER_INVALID;
    struct address_space *space = cursor->space;
    uint64_t flags = spin_lock_irqsave(&space->tree_lock);
    struct page_table_node *node = cursor_seek(cursor, address, false);
    size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    int result = AETHER_NOT_FOUND;
    if (node != NULL && node->owners[index].memory != NULL) {
        struct mapping_owner owner = node->owners[index];
        if (!pin || resource_get(&owner.memory->resource)) {
            /* The record's protections and not the entry's: a page that has not
             * been touched yet has no entry, and what an address may be used
             * for is a property of the mapping rather than of whether its page
             * has arrived. */
            *mapping = (struct page_mapping){
                owner.memory, (size_t)(owner.offset + (address % PAGE_SIZE)),
                owner.protections};
            result = AETHER_OK;
        } else {
            result = AETHER_LIMIT;
        }
    }
    spin_unlock_irqrestore(&space->tree_lock, flags);
    return result;
}

int page_cursor_query(struct page_cursor *cursor, uint64_t address,
                      struct page_mapping *mapping) {
    return cursor_mapping(cursor, address, mapping, true);
}

/* The leaf a single address lands in, walked with no cursor and no caching: the
 * caller holds the tree lock, and the answer is used and dropped before it is
 * let go. */
static struct page_table_node *tree_leaf(struct address_space *space,
                                         uint64_t address) {
    struct page_table_node *node = space->root;
    for (unsigned int level = 1; level < ARCH_PT_LEVELS; ++level) {
        node = node->children[arch_pt_index(address, level - 1)];
        if (node == NULL)
            return NULL;
    }
    return node;
}

int address_space_lookup_page(struct address_space *space, uint64_t address,
                              struct page_mapping *mapping) {
    if (mapping == NULL || space == NULL || address < PAGE_SIZE ||
        address >= USER_LIMIT)
        return AETHER_INVALID;
    uint64_t flags = spin_lock_irqsave(&space->tree_lock);
    struct page_table_node *node = tree_leaf(space, address);
    size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    int result = AETHER_NOT_FOUND;
    if (node != NULL && node->owners[index].memory != NULL) {
        struct mapping_owner owner = node->owners[index];
        if (resource_get(&owner.memory->resource)) {
            /* The record's protections and not the entry's, exactly as
             * `cursor_mapping` reads them: a page that has not been touched has
             * no entry, and what an address may be used for is a property of
             * the mapping rather than of whether its page has arrived. */
            *mapping = (struct page_mapping){
                owner.memory, (size_t)(owner.offset + (address % PAGE_SIZE)),
                owner.protections};
            result = AETHER_OK;
        } else {
            result = AETHER_LIMIT;
        }
    }
    spin_unlock_irqrestore(&space->tree_lock, flags);
    return result;
}

static void destroy_subtree(struct page_table_node *node) {
    for (size_t index = 0; index < ARCH_PT_ENTRIES; ++index) {
        if (node->level + 1 == ARCH_PT_LEVELS) {
            if (node->owners[index].memory != NULL)
                memory_mapping_release(node->owners[index].memory, 1,
                                       node->owners[index].protections);
        } else if (node->children[index] != NULL) {
            destroy_subtree(node->children[index]);
        }
    }
    node_free(node);
}

static void address_space_destroy(struct resource *resource) {
    struct address_space *space = (struct address_space *)resource;
    uint64_t flags = spin_lock_irqsave(&spaces_lock);
    struct address_space **link = &spaces;
    while (*link != space)
        link = &(*link)->next;
    *link = space->next;
    spin_unlock_irqrestore(&spaces_lock, flags);
    for (size_t index = 0; index < ARCH_PT_ENTRIES; ++index)
        arch_pt_store(&space->root->table[index], 0);
    arch_user_invalidate(space->asid, 0, USER_LIMIT);
    destroy_subtree(space->root);
    arch_asid_release(space->asid);
}

static const struct resource_ops address_space_ops = {
    .destroy = address_space_destroy};

struct address_space *address_space_create(void) {
    if (USER_LIMIT > (UINT64_C(1) << 58))
        return NULL;
    struct address_space *space = heap_alloc(sizeof(*space));
    if (space == NULL)
        return NULL;
    space->asid = arch_asid_alloc();
    if (space->asid == 0) {
        (void)heap_free(space);
        return NULL;
    }
    space->root = node_create(0);
    if (space->root == NULL) {
        arch_asid_release(space->asid);
        (void)heap_free(space);
        return NULL;
    }
    arch_address_space_init(space->root->table);
    resource_init(&space->resource, AETHER_ADDRESS_SPACE, &address_space_ops);
    uint64_t flags = spin_lock_irqsave(&spaces_lock);
    space->next = spaces;
    spaces = space;
    spin_unlock_irqrestore(&spaces_lock, flags);
    return space;
}

struct resource *address_space_resource(struct address_space *space) {
    return &space->resource;
}

static int clone_pages(struct address_space *destination,
                       struct resource_clone *clone, struct mapping_owner owner,
                       uint64_t address, size_t count) {
    struct resource *replacement;
    int result =
        resource_clone_resolve(clone, &owner.memory->resource, &replacement);
    if (result != AETHER_OK)
        return result;
    struct memory *memory = (struct memory *)replacement;
    struct page_cursor cursor;
    result = page_cursor_open(&cursor, destination, address, count * PAGE_SIZE);
    if (result != AETHER_OK)
        return result;
    result =
        memory_mapping_acquire(memory, (unsigned int)count, owner.protections);
    size_t mapped = 0;
    if (result == AETHER_OK) {
        for (; mapped < count; ++mapped) {
            uint64_t position = address + mapped * PAGE_SIZE;
            uint64_t flags = spin_lock_irqsave(&destination->tree_lock);
            struct page_table_node *node = cursor_seek(&cursor, position, true);
            if (node == NULL) {
                result = AETHER_NO_MEMORY;
                spin_unlock_irqrestore(&destination->tree_lock, flags);
                break;
            }
            size_t index = arch_pt_index(position, ARCH_PT_LEVELS - 1);
            struct mapping_owner copied = owner;
            copied.memory = memory;
            copied.offset += mapped * PAGE_SIZE;
            node_remember(node, memory);
            node->owners[index] = copied;
            ++node->populated;
            /* A page the parent has not touched is a page the child has not
             * touched either: the child's copy is hole for hole, and the first
             * write on either side makes its own page. */
            arch_pt_store(&node->table[index],
                          memory_entry(memory,
                                       (size_t)(copied.offset / PAGE_SIZE),
                                       copied.protections));
            spin_unlock_irqrestore(&destination->tree_lock, flags);
        }
        if (mapped != count)
            memory_mapping_release(memory, (unsigned int)(count - mapped),
                                   owner.protections);
    }
    page_cursor_close(&cursor);
    return result;
}

static int clone_subtree(struct address_space *destination,
                         struct resource_clone *clone,
                         const struct page_table_node *node, uint64_t base) {
    uint64_t span = arch_pt_span(node->level);
    for (size_t index = 0; index < ARCH_PT_ENTRIES;) {
        uint64_t address = base + index * span;
        if (node->level + 1 != ARCH_PT_LEVELS) {
            int result = node->children[index] == NULL
                             ? AETHER_OK
                             : clone_subtree(destination, clone,
                                             node->children[index], address);
            if (result != AETHER_OK)
                return result;
            ++index;
            continue;
        }
        struct mapping_owner owner = node->owners[index];
        if (owner.memory == NULL) {
            ++index;
            continue;
        }
        size_t count = 1;
        while (index + count < ARCH_PT_ENTRIES) {
            const struct mapping_owner *next = &node->owners[index + count];
            if (next->memory != owner.memory ||
                next->offset != owner.offset + count * PAGE_SIZE ||
                next->protections != owner.protections ||
                next->maximum != owner.maximum)
                break;
            ++count;
        }
        int result = clone_pages(destination, clone, owner, address, count);
        if (result != AETHER_OK)
            return result;
        index += count;
    }
    return AETHER_OK;
}

struct address_space *address_space_clone(struct address_space *source,
                                          struct resource_clone *clone,
                                          int *error) {
    *error = AETHER_INVALID;
    if (source == NULL || clone == NULL)
        return NULL;
    struct address_space *destination = address_space_create();
    if (destination == NULL) {
        *error = AETHER_NO_MEMORY;
        return NULL;
    }
    struct page_cursor cursor;
    *error =
        page_cursor_open(&cursor, source, PAGE_SIZE, USER_LIMIT - PAGE_SIZE);
    if (*error == AETHER_OK) {
        *error = clone_subtree(destination, clone, source->root, 0);
        page_cursor_close(&cursor);
    }
    if (*error == AETHER_OK)
        *error = resource_clone_bind(clone, &source->resource,
                                     &destination->resource);
    if (*error != AETHER_OK) {
        resource_put(&destination->resource);
        return NULL;
    }
    return destination;
}
const void *address_space_root(struct address_space *space) {
    return space->root->table;
}
uint16_t address_space_asid(struct address_space *space) { return space->asid; }

static bool mapping_range_valid(uint64_t address, size_t length) {
    return length != 0 && address >= PAGE_SIZE &&
           ((address | length) & (PAGE_SIZE - 1)) == 0 &&
           range_valid(address, length, USER_LIMIT);
}

/* The first address at or after `start` that carries no mapping. */
static bool next_free(const struct page_table_node *node, uint64_t base,
                      uint64_t start, uint64_t *address) {
    if (node->level + 1 == ARCH_PT_LEVELS && node->populated == ARCH_PT_ENTRIES)
        return false;
    uint64_t span = arch_pt_span(node->level);
    size_t first = start > base ? (size_t)((start - base) / span) : 0;
    if (first >= ARCH_PT_ENTRIES)
        return false;
    for (size_t index = first; index < ARCH_PT_ENTRIES; ++index) {
        uint64_t position = base + index * span;
        if (position >= USER_LIMIT)
            break;
        if (node->level + 1 == ARCH_PT_LEVELS) {
            if (node->owners[index].memory == NULL) {
                *address = position;
                return true;
            }
        } else if (node->children[index] == NULL) {
            /* Nothing is mapped anywhere under this entry. `start` may sit
             * inside it, and it is free from there on. */
            *address = position > start ? position : start;
            return true;
        } else if (next_free(node->children[index], position, start, address)) {
            return true;
        }
        start = position + span;
    }
    return false;
}

/* Where the next page that is *in use* is, which is the other half of
 * `next_free` and the thing a search needs to know how long a free run is. */
static bool next_used(const struct page_table_node *node, uint64_t base,
                      uint64_t start, uint64_t *address) {
    uint64_t span = arch_pt_span(node->level);
    size_t first = start > base ? (size_t)((start - base) / span) : 0;
    if (first >= ARCH_PT_ENTRIES)
        return false;
    for (size_t index = first; index < ARCH_PT_ENTRIES; ++index) {
        uint64_t position = base + index * span;
        if (position >= USER_LIMIT)
            break;
        if (node->level + 1 == ARCH_PT_LEVELS) {
            if (node->owners[index].memory != NULL) {
                *address = position;
                return true;
            }
        } else if (node->children[index] != NULL &&
                   next_used(node->children[index], position, start, address)) {
            return true;
        }
        start = position + span;
    }
    return false;
}

static int segments_length(const struct memory_segment *segments, size_t count,
                           size_t *length) {
    if (segments == NULL || length == NULL || count == 0 || count > 16)
        return AETHER_INVALID;
    size_t total = 0;
    for (size_t index = 0; index < count; ++index) {
        const struct memory_segment *segment = &segments[index];
        if (segment->length == 0 || (segment->length & (PAGE_SIZE - 1)) != 0 ||
            (segment->offset & (PAGE_SIZE - 1)) != 0 ||
            !range_valid(segment->offset, segment->length,
                         segment->memory->size) ||
            (!memory_protections_valid(segment->protections) &&
             !(segment->protections == 0 &&
               segment->memory->private_anonymous)) ||
            segment->length > USER_LIMIT - PAGE_SIZE - total)
            return AETHER_INVALID;
        total += segment->length;
    }
    *length = total;
    return AETHER_OK;
}

int address_space_map(struct address_space *space, uint64_t address,
                      struct memory *memory, size_t offset, size_t length,
                      uint32_t protections) {
    const struct memory_segment segment = {memory, offset, length, protections};
    return address_space_map_segments(space, address, &segment, 1);
}

int address_space_map_any(struct address_space *space, uint64_t hint,
                          struct memory *memory, size_t offset, size_t length,
                          uint32_t protections, uint64_t *address) {
    const struct memory_segment segment = {memory, offset, length, protections};
    return address_space_map_segments_any(space, hint, &segment, 1, address);
}

int address_space_map_anonymous(struct address_space *space, uint64_t hint,
                                size_t length, uint32_t protections, bool fixed,
                                bool replace, uint64_t *address) {
    if (length == 0 || length > USER_LIMIT - PAGE_SIZE ||
        (length & (PAGE_SIZE - 1)) != 0 ||
        (protections != 0 && !memory_protections_valid(protections)) ||
        (replace && !fixed))
        return AETHER_INVALID;
    uint32_t backing =
        AETHER_PROT_READ |
        ((protections & AETHER_PROT_EXECUTE) != 0 ? AETHER_PROT_EXECUTE
                                                  : AETHER_PROT_WRITE);
    struct memory *memory = memory_create(length, backing);
    if (memory == NULL)
        return AETHER_NO_MEMORY;
    /* No handle to this backing escapes. Changes of execution permission
     * replace it with a private copy, preserving immutable executable pages. */
    memory->private_anonymous = true;
    int result;
    if (fixed) {
        result = replace ? address_space_replace(space, hint, memory, 0, length,
                                                 protections)
                         : address_space_map(space, hint, memory, 0, length,
                                             protections);
        if (result == AETHER_OK)
            *address = hint;
    } else {
        result = address_space_map_any(space, hint, memory, 0, length,
                                       protections, address);
    }
    resource_put(&memory->resource);
    return result;
}

int address_space_map_segments(struct address_space *space, uint64_t address,
                               const struct memory_segment *segments,
                               size_t count) {
    size_t length = 0;
    int result = segments_length(segments, count, &length);
    if (result != AETHER_OK || !mapping_range_valid(address, length))
        return AETHER_INVALID;
    struct page_cursor cursor;
    result = page_cursor_open(&cursor, space, address, length);
    if (result != AETHER_OK)
        return result;
    size_t acquired = 0;
    for (; acquired < count; ++acquired) {
        const struct memory_segment *segment = &segments[acquired];
        result = memory_mapping_acquire(
            segment->memory, (unsigned int)(segment->length / PAGE_SIZE),
            segment->protections);
        if (result != AETHER_OK)
            break;
    }
    size_t mapped = 0;
    size_t segment_index = 0;
    size_t segment_offset = 0;
    while (result == AETHER_OK && mapped < length) {
        unsigned int batch = 0;
        uint64_t flags = spin_lock_irqsave(&space->tree_lock);
        while (batch < MAP_BATCH && mapped < length) {
            const struct memory_segment *segment = &segments[segment_index];
            struct memory *memory = segment->memory;
            uint32_t protections = segment->protections;
            size_t offset = segment->offset + segment_offset;
            struct page_table_node *node =
                cursor_seek(&cursor, address + mapped, true);
            size_t index = arch_pt_index(address + mapped, ARCH_PT_LEVELS - 1);
            if (node == NULL) {
                result = AETHER_NO_MEMORY;
                break;
            }
            if (node->owners[index].memory != NULL) {
                result = AETHER_EXISTS;
                break;
            }
            /* The record first, and the entry only if there is a page to point
             * at. */
            node_remember(node, memory);
            node->owners[index] = (struct mapping_owner){
                memory, offset, protections,
                memory->private_anonymous
                    ? AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE
                    : protections};
            ++node->populated;
            arch_pt_store(
                &node->table[index],
                memory_entry(memory, offset / PAGE_SIZE, protections));
            mapped += PAGE_SIZE;
            ++batch;
            segment_offset += PAGE_SIZE;
            if (segment_offset == segment->length) {
                ++segment_index;
                segment_offset = 0;
            }
        }
        spin_unlock_irqrestore(&space->tree_lock, flags);
    }
    if (result != AETHER_OK) {
        for (size_t rollback = 0; rollback < mapped; rollback += PAGE_SIZE) {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            struct page_table_node *node =
                cursor_seek(&cursor, address + rollback, false);
            size_t index =
                arch_pt_index(address + rollback, ARCH_PT_LEVELS - 1);
            arch_pt_store(&node->table[index], 0);
            node->owners[index] = (struct mapping_owner){0};
            --node->populated;
            spin_unlock_irqrestore(&space->tree_lock, flags);
        }
        arch_user_invalidate(space->asid, address, mapped);
        for (size_t index = 0; index < acquired; ++index)
            memory_mapping_release(
                segments[index].memory,
                (unsigned int)(segments[index].length / PAGE_SIZE),
                segments[index].protections);
    } else {
        arch_user_invalidate(space->asid, address, length);
    }
    page_cursor_close(&cursor);
    return result;
}

static int map_in_range(struct address_space *space, uint64_t start,
                        uint64_t limit, const struct memory_segment *segments,
                        size_t count, size_t length, uint64_t *address) {
    uint64_t candidate = start;
    while (candidate < limit && length <= limit - candidate) {
        uint64_t free_from = candidate;
        uint64_t flags = spin_lock_irqsave(&space->tree_lock);
        bool found = next_free(space->root, 0, candidate, &free_from);
        spin_unlock_irqrestore(&space->tree_lock, flags);
        if (!found)
            return AETHER_NO_MEMORY;
        if (free_from > candidate)
            candidate = free_from;
        if (candidate >= limit || length > limit - candidate)
            return AETHER_NO_MEMORY;
        /* How long this free run is, so that the mapping below is asked for a
         * range that is known to be free before anything is written. */
        uint64_t used_from = 0;
        flags = spin_lock_irqsave(&space->tree_lock);
        bool occupied = next_used(space->root, 0, candidate, &used_from);
        spin_unlock_irqrestore(&space->tree_lock, flags);
        if (occupied && used_from > candidate &&
            length > used_from - candidate) {
            candidate = used_from + PAGE_SIZE;
            continue;
        }
        int result =
            address_space_map_segments(space, candidate, segments, count);
        if (result == AETHER_OK) {
            *address = candidate;
            return AETHER_OK;
        }
        /* Only a race reaches here now: the range was free when it was asked
         * about and something took it in between. */
        if (result != AETHER_EXISTS)
            return result;
        candidate += PAGE_SIZE;
    }
    return AETHER_NO_MEMORY;
}

int address_space_map_segments_any(struct address_space *space, uint64_t hint,
                                   const struct memory_segment *segments,
                                   size_t count, uint64_t *address) {
    size_t length = 0;
    int result = segments_length(segments, count, &length);
    if (result != AETHER_OK || address == NULL ||
        (hint != 0 && (hint & (PAGE_SIZE - 1)) != 0))
        return AETHER_INVALID;
    uint64_t start = hint != 0 ? hint : ALIGN_DOWN(USER_LIMIT / 2, PAGE_SIZE);
    if (start < PAGE_SIZE)
        start = PAGE_SIZE;
    result = map_in_range(space, start, USER_LIMIT, segments, count, length,
                          address);
    if (result == AETHER_NO_MEMORY && start != PAGE_SIZE)
        result = map_in_range(space, PAGE_SIZE, start, segments, count, length,
                              address);
    return result;
}

/* Give an address that is mapped but has no page yet the page it reads as --
 * see the note on this in the kernel's `address_space.h`. */
int address_space_demand(struct address_space *space, uint64_t address,
                         bool missing, uint32_t needed, bool *parked) {
    if (parked != NULL)
        *parked = false;
    if (space == NULL || address < PAGE_SIZE || address >= USER_LIMIT)
        return AETHER_NOT_FOUND;
    address = ALIGN_DOWN(address, PAGE_SIZE);
    struct page_cursor cursor;
    int opened = page_cursor_open(&cursor, space, address, PAGE_SIZE);
    if (opened != AETHER_OK)
        return opened;
    uint64_t flags = spin_lock_irqsave(&space->tree_lock);
    struct page_table_node *node = cursor_seek(&cursor, address, false);
    size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    bool recorded = node != NULL && node->owners[index].memory != NULL;
    struct mapping_owner owner =
        recorded ? node->owners[index] : (struct mapping_owner){0};
    bool installed = node != NULL && node->table[index] != 0;
    uint32_t access = installed ? arch_pt_protections(node->table[index]) : 0;
    spin_unlock_irqrestore(&space->tree_lock, flags);
    if (!recorded) {
        page_cursor_close(&cursor);
        return AETHER_NOT_FOUND;
    }
    /* What the access needs, against what the mapping allows: a write fault
     * needs a writable record and a fetch needs an executable one, and every
     * access needs the page to be readable at all -- which is what refuses a
     * mapping whose protections are none. */
    if ((owner.protections & needed) != needed) {
        page_cursor_close(&cursor);
        return AETHER_DENIED;
    }
    /* A concurrent fault can install the page before this cursor opens. An
     * installed page already answering the access leaves nothing to make -- a
     * lookup that faulted on one is one whose translation is older than the
     * entry, so that translation is dropped here and the access runs again. */
    if (installed && (access & needed) == needed) {
        if (!missing)
            arch_user_invalidate(space->asid, address, PAGE_SIZE);
        page_cursor_close(&cursor);
        return AETHER_OK;
    }
    if (!missing && (!installed || (needed & AETHER_PROT_WRITE) == 0 ||
                     !owner.memory->cow)) {
        page_cursor_close(&cursor);
        return AETHER_FAULT;
    }
    /* A page of an object with a pager is not this kernel's to make: it is read
     * from a file, and the fault asks for it and waits here. */
    if (!memory_page_supplied(owner.memory,
                              (size_t)(owner.offset / PAGE_SIZE))) {
        struct memory *pager = owner.memory;
        size_t page_index = (size_t)(owner.offset / PAGE_SIZE);
        page_cursor_close(&cursor);
        if (!memory_demand(pager, page_index, parked))
            return AETHER_FAULT;
        if (page_cursor_open(&cursor, space, address, PAGE_SIZE) != AETHER_OK)
            return AETHER_FAULT;
        flags = spin_lock_irqsave(&space->tree_lock);
        node = cursor_seek(&cursor, address, false);
        index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
        recorded = node != NULL && node->owners[index].memory != NULL;
        owner = recorded ? node->owners[index] : (struct mapping_owner){0};
        installed = node != NULL && node->table[index] != 0;
        access = installed ? arch_pt_protections(node->table[index]) : 0;
        spin_unlock_irqrestore(&space->tree_lock, flags);
        if (!recorded || owner.memory != pager ||
            (owner.protections & needed) != needed) {
            page_cursor_close(&cursor);
            return AETHER_FAULT;
        }
        if (installed && (access & needed) == needed) {
            page_cursor_close(&cursor);
            return AETHER_OK;
        }
    }
    /* The page is made without the tree lock held: the allocator has a lock of
     * its own and this file's rule is that the two are never held together. */
    void *page =
        (needed & AETHER_PROT_WRITE) != 0
            ? memory_page(owner.memory, (size_t)(owner.offset / PAGE_SIZE))
            : memory_page_read(owner.memory,
                               (size_t)(owner.offset / PAGE_SIZE));
    if (page == NULL) {
        page_cursor_close(&cursor);
        /* The object had no page to give and the allocator none to make one
         * with: memory ran out, which is not a bad address. */
        return AETHER_NO_MEMORY;
    }
    flags = spin_lock_irqsave(&space->tree_lock);
    node = cursor_seek(&cursor, address, false);
    index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    /* Another fault on the same page -- this thread's or another's -- may have
     * installed the entry while the page was being made. */
    if (node != NULL && node->owners[index].memory != NULL &&
        node->owners[index].memory == owner.memory &&
        node->owners[index].offset == owner.offset)
        arch_pt_store(&node->table[index],
                      memory_entry(owner.memory,
                                   (size_t)(owner.offset / PAGE_SIZE),
                                   owner.protections));
    spin_unlock_irqrestore(&space->tree_lock, flags);
    arch_user_invalidate(space->asid, address, PAGE_SIZE);
    page_cursor_close(&cursor);
    return AETHER_OK;
}

static int check_range(struct page_cursor *cursor, uint32_t protections) {
    struct address_space *space = cursor->space;
    for (uint64_t address = cursor->start; address < cursor->end;
         address += PAGE_SIZE) {
        uint64_t flags = spin_lock_irqsave(&space->tree_lock);
        struct page_table_node *node = cursor_seek(cursor, address, false);
        size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
        int result = AETHER_OK;
        if (node == NULL || node->owners[index].memory == NULL)
            result = AETHER_NOT_FOUND;
        else if ((protections != 0 &&
                  node->owners[index].memory->kind == MEMORY_DEVICE) ||
                 (node->owners[index].protections & protections) != protections)
            result = AETHER_DENIED;
        spin_unlock_irqrestore(&space->tree_lock, flags);
        if (result != AETHER_OK)
            return result;
    }
    return AETHER_OK;
}

static int replace_mapping(struct address_space *space, uint64_t address,
                           struct memory *memory, size_t offset, size_t length,
                           uint32_t protections, bool existing) {
    const struct memory_segment segment = {memory, offset, length, protections};
    size_t checked_length;
    if (!mapping_range_valid(address, length) ||
        segments_length(&segment, 1, &checked_length) != AETHER_OK)
        return AETHER_INVALID;
    struct page_cursor cursor;
    int result = page_cursor_open(&cursor, space, address, length);
    if (result != AETHER_OK)
        return result;
    struct page_table_node **leaves = NULL;
    size_t retained = 0;
    const uint64_t leaf_span = arch_pt_span(ARCH_PT_LEVELS - 2);
    const uint64_t first_leaf = ALIGN_DOWN(address, leaf_span);
    if (existing) {
        result = check_range(&cursor, 0);
    } else {
        /* Allocate every required leaf before changing an owner. Holding the
         * range cursor throughout prevents an allocator or a fault from
         * observing an unmapped gap; allocation failure preserves old pages. */
        size_t count =
            (size_t)((address + length - 1 - first_leaf) / leaf_span + 1);
        leaves = heap_alloc(count * sizeof(*leaves));
        if (leaves == NULL)
            result = AETHER_NO_MEMORY;
        for (size_t i = 0; result == AETHER_OK && i < count; ++i) {
            uint64_t position = i == 0 ? address : first_leaf + i * leaf_span;
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            struct page_table_node *node = cursor_seek(&cursor, position, true);
            if (node != NULL) {
                /* A cursor normally prunes empty leaves when it moves on. */
                ++node->users;
                leaves[retained++] = node;
            }
            spin_unlock_irqrestore(&space->tree_lock, flags);
            if (node == NULL) {
                result = AETHER_NO_MEMORY;
                break;
            }
        }
    }
    if (result == AETHER_OK)
        result = memory_mapping_acquire(
            memory, (unsigned int)(length / PAGE_SIZE), protections);
    if (leaves != NULL && result != AETHER_OK) {
        uint64_t flags = spin_lock_irqsave(&space->tree_lock);
        for (size_t i = 0; i < retained; ++i)
            --leaves[i]->users;
        for (size_t i = retained; i != 0; --i) {
            uint64_t position =
                i == 1 ? address : first_leaf + (i - 1) * leaf_span;
            (void)cursor_seek(&cursor, position, false);
        }
        spin_unlock_irqrestore(&space->tree_lock, flags);
    }
    if (result != AETHER_OK) {
        page_cursor_close(&cursor);
        if (leaves != NULL)
            (void)heap_free(leaves);
        return result;
    }
    for (size_t replaced = 0; replaced < length;) {
        struct mapping_owner retired[UNMAP_BATCH];
        size_t start = replaced;
        size_t count = 0;
        while (replaced < length && count < UNMAP_BATCH) {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            struct page_table_node *node =
                cursor_seek(&cursor, address + replaced, false);
            size_t index =
                arch_pt_index(address + replaced, ARCH_PT_LEVELS - 1);
            retired[count++] = node->owners[index];
            arch_pt_store(&node->table[index], 0);
            spin_unlock_irqrestore(&space->tree_lock, flags);
            replaced += PAGE_SIZE;
        }
        arch_user_invalidate(space->asid, address + start, replaced - start);
        for (size_t position = start; position < replaced;
             position += PAGE_SIZE) {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            struct page_table_node *node =
                cursor_seek(&cursor, address + position, false);
            size_t index =
                arch_pt_index(address + position, ARCH_PT_LEVELS - 1);
            node_remember(node, memory);
            node->owners[index] = (struct mapping_owner){
                memory, offset + position, protections,
                memory->private_anonymous
                    ? AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE
                    : protections};
            if (retired[(position - start) / PAGE_SIZE].memory == NULL)
                ++node->populated;
            /* Whether there is an entry to write is the same question as
             * everywhere else: a page that is not there yet is mapped by its
             * record, and the entry arrives with the page. */
            arch_pt_store(&node->table[index],
                          memory_entry(memory, (offset + position) / PAGE_SIZE,
                                       protections));
            spin_unlock_irqrestore(&space->tree_lock, flags);
        }
        arch_user_invalidate(space->asid, address + start, replaced - start);
        for (size_t index = 0; index < count; ++index)
            if (retired[index].memory != NULL)
                memory_mapping_release(retired[index].memory, 1,
                                       retired[index].protections);
    }
    if (leaves != NULL) {
        uint64_t flags = spin_lock_irqsave(&space->tree_lock);
        for (size_t i = 0; i < retained; ++i)
            --leaves[i]->users;
        spin_unlock_irqrestore(&space->tree_lock, flags);
        (void)heap_free(leaves);
    }
    page_cursor_close(&cursor);
    return AETHER_OK;
}

int address_space_remap(struct address_space *space, uint64_t address,
                        struct memory *memory, size_t offset, size_t length,
                        uint32_t protections) {
    return replace_mapping(space, address, memory, offset, length, protections,
                           true);
}

int address_space_replace(struct address_space *space, uint64_t address,
                          struct memory *memory, size_t offset, size_t length,
                          uint32_t protections) {
    return replace_mapping(space, address, memory, offset, length, protections,
                           false);
}

static bool private_copy_needed(struct mapping_owner owner,
                                uint32_t protections) {
    return owner.memory->private_anonymous &&
           (protections & owner.memory->protections) != protections;
}

static struct mapping_owner protect_owner(struct page_cursor *cursor,
                                          uint64_t address) {
    struct address_space *space = cursor->space;
    uint64_t flags = spin_lock_irqsave(&space->tree_lock);
    struct page_table_node *node = cursor_seek(cursor, address, false);
    size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    struct mapping_owner owner =
        node != NULL ? node->owners[index] : (struct mapping_owner){0};
    spin_unlock_irqrestore(&space->tree_lock, flags);
    return owner;
}

int address_space_protect(struct address_space *space, uint64_t address,
                          size_t length, uint32_t protections) {
    if (!mapping_range_valid(address, length) ||
        (protections != 0 && !memory_protections_valid(protections)))
        return AETHER_INVALID;
    struct page_cursor cursor;
    int result = page_cursor_open(&cursor, space, address, length);
    if (result != AETHER_OK)
        return result;
    /* Prepare private copies before changing any mapping. A failed allocation
     * or an invalid page later in the range must leave the original range
     * untouched. Only instantiated anonymous pages need copying. */
    struct memory *replacement = NULL;
    for (size_t offset = 0; offset < length; offset += PAGE_SIZE) {
        struct mapping_owner owner = protect_owner(&cursor, address + offset);
        if (owner.memory == NULL) {
            result = AETHER_NOT_FOUND;
            break;
        }
        if ((protections & owner.maximum) != protections) {
            result = AETHER_DENIED;
            break;
        }
        if (!private_copy_needed(owner, protections))
            continue;
        if (replacement == NULL) {
            replacement =
                memory_create(length, AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (replacement == NULL) {
                result = AETHER_NO_MEMORY;
                break;
            }
            replacement->private_anonymous = true;
        }
        if (memory_page_present(owner.memory,
                                (size_t)(owner.offset / PAGE_SIZE))) {
            result = memory_copy(owner.memory, owner.offset, replacement,
                                 offset, PAGE_SIZE);
            if (result != AETHER_OK)
                break;
        }
    }
    if (result == AETHER_OK && replacement != NULL &&
        (protections & AETHER_PROT_EXECUTE) != 0)
        result = memory_seal(replacement);

    size_t acquired = 0;
    for (; result == AETHER_OK && acquired < length; acquired += PAGE_SIZE) {
        struct mapping_owner owner = protect_owner(&cursor, address + acquired);
        struct memory *memory = private_copy_needed(owner, protections)
                                    ? replacement
                                    : owner.memory;
        result = memory_mapping_acquire(memory, 1, protections);
        if (result != AETHER_OK)
            break;
    }
    if (result != AETHER_OK) {
        for (size_t offset = 0; offset < acquired; offset += PAGE_SIZE) {
            struct mapping_owner owner =
                protect_owner(&cursor, address + offset);
            struct memory *memory = private_copy_needed(owner, protections)
                                        ? replacement
                                        : owner.memory;
            memory_mapping_release(memory, 1, protections);
        }
        if (replacement != NULL)
            resource_put(&replacement->resource);
        page_cursor_close(&cursor);
        return result;
    }
    for (size_t offset = 0; offset < length;) {
        struct mapping_owner retired[UNMAP_BATCH];
        size_t count = 0;
        size_t start = offset;
        while (offset < length && count < UNMAP_BATCH) {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            struct page_table_node *node =
                cursor_seek(&cursor, address + offset, false);
            size_t index = arch_pt_index(address + offset, ARCH_PT_LEVELS - 1);
            struct mapping_owner owner = node->owners[index];
            struct mapping_owner updated = owner;
            if (private_copy_needed(owner, protections)) {
                updated.memory = replacement;
                updated.offset = offset;
            }
            updated.protections = protections;
            struct memory *memory = updated.memory;
            retired[count++] = owner;
            node_remember(node, memory);
            node->owners[index] = updated;
            arch_pt_store(&node->table[index],
                          memory_entry(memory,
                                       (size_t)(updated.offset / PAGE_SIZE),
                                       protections));
            spin_unlock_irqrestore(&space->tree_lock, flags);
            offset += PAGE_SIZE;
        }
        arch_user_invalidate(space->asid, address + start, offset - start);
        for (size_t index = 0; index < count; ++index)
            memory_mapping_release(retired[index].memory, 1,
                                   retired[index].protections);
    }
    if (replacement != NULL)
        resource_put(&replacement->resource);
    page_cursor_close(&cursor);
    return AETHER_OK;
}

int address_space_unmap(struct address_space *space, uint64_t address,
                        size_t length) {
    if (!mapping_range_valid(address, length))
        return AETHER_INVALID;
    struct page_cursor cursor;
    int result = page_cursor_open(&cursor, space, address, length);
    if (result != AETHER_OK)
        return result;
    result = check_range(&cursor, 0);
    if (result != AETHER_OK) {
        page_cursor_close(&cursor);
        return result;
    }
    for (size_t offset = 0; offset < length;) {
        struct mapping_owner retired[UNMAP_BATCH];
        size_t count = 0;
        size_t start = offset;
        bool invalidate = false;
        uint64_t flags = spin_lock_irqsave(&space->tree_lock);
        while (offset < length && count < UNMAP_BATCH) {
            struct page_table_node *node =
                cursor_seek(&cursor, address + offset, false);
            size_t index = arch_pt_index(address + offset, ARCH_PT_LEVELS - 1);
            retired[count++] = node->owners[index];
            invalidate |= node->table[index] != 0;
            arch_pt_store(&node->table[index], 0);
            node->owners[index] = (struct mapping_owner){0};
            --node->populated;
            offset += PAGE_SIZE;
        }
        spin_unlock_irqrestore(&space->tree_lock, flags);
        if (invalidate)
            arch_user_invalidate(space->asid, address + start, offset - start);
        for (size_t index = 0; index < count; ++index)
            memory_mapping_release(retired[index].memory, 1,
                                   retired[index].protections);
    }
    page_cursor_close(&cursor);
    return AETHER_OK;
}

static int copy_range(struct address_space *space, uint64_t user, void *kernel,
                      size_t length, bool write) {
    if (length == 0)
        return AETHER_OK;
    /* Everything inside one page -- which is what a syscall's own structure
     * comes to, a message or a wait descriptor or a futex word -- is answered
     * without a cursor. */
    if (user >= PAGE_SIZE && user < USER_LIMIT &&
        (user & (PAGE_SIZE - 1)) + length <= PAGE_SIZE &&
        range_valid(user, length, USER_LIMIT)) {
        /* Small resident copies stay under the mapping lock without a pin. */
        if (space != NULL && length <= COPY_LOCKED_LIMIT) {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            struct page_table_node *node = tree_leaf(space, user);
            size_t index = arch_pt_index(user, ARCH_PT_LEVELS - 1);
            struct mapping_owner *owner =
                node != NULL ? &node->owners[index] : NULL;
            int result = AETHER_NOT_FOUND;
            void *page = NULL;
            size_t offset = 0;
            struct memory *locked = NULL;
            uint64_t memory_flags = 0;
            if (LIKELY(owner != NULL && owner->memory != NULL)) {
                uint32_t needed = write ? AETHER_PROT_WRITE : AETHER_PROT_READ;
                result = AETHER_DENIED;
                if (LIKELY((owner->protections & needed) == needed &&
                           owner->memory->kind != MEMORY_DEVICE)) {
                    offset = (size_t)(owner->offset + user % PAGE_SIZE);
                    locked = owner->memory;
                    memory_flags = spin_lock_irqsave(&locked->lock);
                    page = memory_page_peek(locked, offset / PAGE_SIZE);
                    if (write &&
                        (memory_page_protections(locked, offset / PAGE_SIZE,
                                                 owner->protections) &
                         AETHER_PROT_WRITE) == 0)
                        page = NULL;
                    result = AETHER_OK;
                }
            }
            if (LIKELY(page != NULL)) {
                void *within = (char *)page + offset % PAGE_SIZE;
                if (write)
                    memcpy(within, kernel, length);
                else
                    memcpy(kernel, within, length);
            }
            if (locked != NULL)
                spin_unlock_irqrestore(&locked->lock, memory_flags);
            spin_unlock_irqrestore(&space->tree_lock, flags);
            if (page != NULL || result != AETHER_OK)
                return result;
            /* Materialising a missing page may allocate; do it unlocked. */
        }
        struct page_mapping mapping;
        int result = address_space_lookup_page(space, user, &mapping);
        if (result != AETHER_OK)
            return result;
        uint32_t needed = write ? AETHER_PROT_WRITE : AETHER_PROT_READ;
        if ((mapping.protections & needed) != needed ||
            mapping.memory->kind == MEMORY_DEVICE)
            result = AETHER_DENIED;
        else {
            result = write ? memory_write_fragment(
                                 mapping.memory, mapping.offset / PAGE_SIZE,
                                 mapping.offset % PAGE_SIZE, kernel, length)
                           : memory_read_fragment(
                                 mapping.memory, mapping.offset / PAGE_SIZE,
                                 mapping.offset % PAGE_SIZE, kernel, length);
        }
        resource_put(&mapping.memory->resource);
        return result;
    }
    struct page_cursor cursor;
    int result = page_cursor_open(&cursor, space, user, length);
    if (result != AETHER_OK)
        return result;
    result = check_range(&cursor, write ? AETHER_PROT_WRITE : AETHER_PROT_READ);
    if (result == AETHER_OK) {
        for (size_t copied = 0; copied < length;) {
            struct page_mapping mapping;
            result = cursor_mapping(&cursor, user + copied, &mapping, false);
            if (result != AETHER_OK)
                break;
            size_t offset = mapping.offset % PAGE_SIZE;
            size_t count = MIN(length - copied, (size_t)PAGE_SIZE - offset);
            result =
                write
                    ? memory_write_fragment(mapping.memory,
                                            mapping.offset / PAGE_SIZE, offset,
                                            (char *)kernel + copied, count)
                    : memory_read_fragment(mapping.memory,
                                           mapping.offset / PAGE_SIZE, offset,
                                           (char *)kernel + copied, count);
            if (result != AETHER_OK)
                break;
            copied += count;
        }
    }
    page_cursor_close(&cursor);
    return result;
}

int address_space_read(struct address_space *space, void *destination,
                       uint64_t source, size_t length) {
    return copy_range(space, source, destination, length, false);
}

int address_space_write(struct address_space *space, uint64_t destination,
                        const void *source, size_t length) {
    return copy_range(space, destination, (void *)source, length, true);
}

/* Which pages of a range are mapped, one byte each: the whole of what a program
 * can be told about its own memory here, and the whole of what `mincore` asks.
 */
int address_space_mincore(struct address_space *space, uint64_t address,
                          size_t pages, unsigned char *vector) {
    if (vector == NULL || pages == 0)
        return AETHER_INVALID;
    /* Three refusals before the walk, and each is a different thing to the
     * caller. */
    if ((address & (PAGE_SIZE - 1)) != 0)
        return AETHER_INVALID;
    if (address < PAGE_SIZE || address >= USER_LIMIT ||
        pages > (USER_LIMIT - address) / PAGE_SIZE)
        return AETHER_NOT_FOUND;
    struct page_cursor cursor;
    int result = page_cursor_open(&cursor, space, address, pages * PAGE_SIZE);
    if (result != AETHER_OK)
        return result;
    for (size_t index = 0; index < pages; ++index) {
        struct page_mapping mapping;
        result = cursor_mapping(&cursor, address + index * PAGE_SIZE, &mapping,
                                false);
        if (result != AETHER_OK)
            break;
        vector[index] = 1;
    }
    page_cursor_close(&cursor);
    return result;
}
