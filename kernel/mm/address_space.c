#include <kernel/address_space.h>
#include <kernel/clone.h>
#include <kernel/device.h>
#include <kernel/heap.h>
#include <kernel/page.h>
#include <kernel/spinlock.h>

/* The length a caller rounds its mappings to, against the one the page tables
 * here are actually laid out in. */
_Static_assert(AETHER_PAGE_SIZE == PAGE_SIZE, "the ABI's page size is the "
                                              "one this architecture maps in");

#define MAP_BATCH ARCH_PT_ENTRIES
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
    uint64_t memories[4];
    uint64_t page_groups[4];
    /* A full leaf with no installed translations needs one mapping record.
     * Allocate its table when a fault installs a page or a range is split. */
    struct mapping_owner reservation;
};

static struct mapping_owner mapping_at(const struct page_table_node *node,
                                       size_t index) {
    if (node == NULL)
        return (struct mapping_owner){0};
    if (node->table != NULL)
        return node->owners[index];
    struct mapping_owner owner = node->reservation;
    owner.offset += index * PAGE_SIZE;
    return owner;
}

struct address_space {
    struct resource resource;
    struct spinlock tree_lock;
    struct spinlock range_lock;
    struct page_cursor *ranges;
    struct page_table_node *root;
    uint64_t map_hint;
    uint16_t asid;
    struct address_space *next;
};

/* Only COW sharing/replacement walks this registry. Resident accesses use the
 * usual per-space locks. Entries stay live until all alias TLBs are flushed. */
static struct address_space *spaces;
static struct spinlock spaces_lock;

static uint64_t pointer_hash(const void *pointer) {
    uint64_t value = (uint64_t)(uintptr_t)pointer >> 4;
    value ^= value >> 17;
    return value * UINT64_C(0x9e3779b97f4a7c15);
}

static arch_pte_t memory_entry(struct address_space *space,
                               struct memory *memory, size_t index,
                               uint32_t protections) {
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    void *page = memory_page_peek(memory, index);
    protections = memory_page_protections(memory, index, protections);
    arch_pte_t entry = 0;
    if (page != NULL && protections != 0) {
        uint64_t hash = pointer_hash(space);
        for (size_t word = 0; word < 4; ++word) {
            uint32_t bit = UINT32_C(1) << ((hash >> (word * 5)) & 31);
            uint32_t bits = atomic_load_explicit(&memory->resident_spaces[word],
                                                 memory_order_relaxed);
            if ((bits & bit) == 0)
                atomic_store_explicit(&memory->resident_spaces[word],
                                      bits | bit, memory_order_release);
        }
        if ((protections & AETHER_PROT_WRITE) != 0)
            memory->writable_translations = true;
        if ((protections & AETHER_PROT_EXECUTE) != 0)
            arch_user_sync_code(page);
        /* A slice can ask DMA memory, which is RAM, for an uncached mapping. */
        bool device = memory->kind == MEMORY_DEVICE ||
                      (memory->slice_source != NULL &&
                       memory->slice_cache != AETHER_SLICE_DEFAULT);
        entry = device ? arch_pt_device_page(page, protections,
                                             device_write_combine(memory))
                       : arch_pt_page(page, protections);
    }
    spin_unlock_irqrestore(&memory->lock, flags);
    return entry;
}

/* Track resident translations, excluding untouched reservations from COW
 * scans. Bits stay set: stale bits cost a scan, never an alias. */
static uint64_t page_group_hash(const struct memory *memory, size_t page) {
    return pointer_hash(memory) ^
           ((page / 64 + 1) * UINT64_C(0xd6e8feb86659fd93));
}

static bool filter_contains(const uint64_t *filter, uint64_t hash) {
    for (size_t word = 0; word < 4; ++word)
        if ((filter[word] & (UINT64_C(1) << ((hash >> (word * 6)) & 63))) == 0)
            return false;
    return true;
}

static void node_remember(struct page_table_node *node,
                          const struct memory *memory, size_t page) {
    uint64_t hash = pointer_hash(memory);
    uint64_t group_hash = page_group_hash(memory, page);
    while (node != NULL) {
        bool changed = false;
        for (size_t word = 0; word < 4; ++word) {
            uint64_t bit = UINT64_C(1) << ((hash >> (word * 6)) & 63);
            changed |= (node->memories[word] & bit) == 0;
            node->memories[word] |= bit;
            bit = UINT64_C(1) << ((group_hash >> (word * 6)) & 63);
            changed |= (node->page_groups[word] & bit) == 0;
            node->page_groups[word] |= bit;
        }
        if (!changed)
            break;
        node = node->parent;
    }
}

static void node_store_page(struct page_table_node *node, size_t index,
                            struct memory *memory, arch_pte_t entry) {
    if (entry != 0)
        node_remember(node, memory,
                      (size_t)(node->owners[index].offset / PAGE_SIZE));
    arch_pt_store(&node->table[index], entry);
}

struct refresh_range {
    uint64_t first;
    uint64_t end;
};

/* Visit one leaf per hold, so a COW snapshot cannot monopolize the tree lock.
 */
static bool refresh_subtree(struct address_space *space,
                            struct page_table_node *node, uint64_t base,
                            uint64_t start, struct memory *memory, size_t first,
                            size_t count, struct refresh_range *changed,
                            uint64_t *resume) {
    if (node->table == NULL ||
        !filter_contains(node->memories, pointer_hash(memory)) ||
        (count == 1 &&
         !filter_contains(node->page_groups, page_group_hash(memory, first))))
        return false;
    uint64_t span = arch_pt_span(node->level);
    size_t begin = start > base ? (size_t)((start - base) / span) : 0;
    for (size_t index = begin; index < ARCH_PT_ENTRIES; ++index) {
        uint64_t address = base + index * span;
        if (node->level + 1 != ARCH_PT_LEVELS) {
            if (node->children[index] != NULL &&
                refresh_subtree(space, node->children[index], address, start,
                                memory, first, count, changed, resume))
                return true;
            continue;
        }
        struct mapping_owner owner = node->owners[index];
        size_t page = (size_t)(owner.offset / PAGE_SIZE);
        if (owner.memory != memory || node->table[index] == 0 || page < first ||
            page - first >= count)
            continue;
        arch_pte_t entry = memory_entry(space, memory, page, owner.protections);
        if (node->table[index] != entry) {
            node_store_page(node, index, memory, entry);
        }
        /* Another refresh may have replaced the PTE but still owe its TLB
         * shootdown. Complete our own barrier before exposing a snapshot. */
        changed->first = MIN(changed->first, address);
        changed->end = MAX(changed->end, address + PAGE_SIZE);
    }
    if (node->level + 1 != ARCH_PT_LEVELS)
        return false;
    *resume = base + ARCH_PT_ENTRIES * span;
    return true;
}

/* Retain one registry member at a time. Remote TLB shootdowns must run with
 * neither registry nor tree lock held: another CPU may be waiting for either
 * lock with interrupts disabled, and must be free to acknowledge the IPI. */
static struct address_space *next_space(struct address_space *previous,
                                        const struct memory *memory) {
    uint64_t flags = spin_lock_irqsave(&spaces_lock);
    struct address_space *space = previous != NULL ? previous->next : spaces;
    while (space != NULL) {
        uint64_t hash = pointer_hash(space);
        bool resident = true;
        for (size_t word = 0; word < 4; ++word)
            if ((atomic_load_explicit(&memory->resident_spaces[word],
                                      memory_order_acquire) &
                 (UINT32_C(1) << ((hash >> (word * 5)) & 31))) == 0)
                resident = false;
        if (resident && resource_get(&space->resource))
            break;
        space = space->next;
    }
    spin_unlock_irqrestore(&spaces_lock, flags);
    return space;
}

void address_space_memory_refresh(struct memory *memory, size_t first,
                                  size_t count) {
    if (count == 0)
        count = memory->size / PAGE_SIZE;
    struct address_space *space = next_space(NULL, memory);
    while (space != NULL) {
        struct refresh_range changed = {.first = USER_LIMIT};
        uint64_t resume = 0;
        bool visited;
        do {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            visited = refresh_subtree(space, space->root, 0, resume, memory,
                                      first, count, &changed, &resume);
            spin_unlock_irqrestore(&space->tree_lock, flags);
        } while (visited && resume < USER_LIMIT);
        if (changed.end != 0)
            arch_user_invalidate(space->asid, changed.first,
                                 changed.end - changed.first);
        struct address_space *next = next_space(space, memory);
        resource_put(&space->resource);
        space = next;
    }
}

static bool node_allocate_tables(struct page_table_node *node) {
    arch_pte_t *table = page_alloc(0);
    if (table == NULL)
        return false;
    size_t bytes = ARCH_PT_ENTRIES * (node->level + 1 == ARCH_PT_LEVELS
                                          ? sizeof(struct mapping_owner)
                                          : sizeof(struct page_table_node *));
    unsigned int order = 0;
    while (((size_t)PAGE_SIZE << order) < bytes)
        ++order;
    void *slots = page_alloc(order);
    if (slots == NULL) {
        (void)page_free(table);
        return false;
    }
    node->slots = slots;
    node->table = table;
    return true;
}

static struct page_table_node *node_create(unsigned int level, bool compact) {
    struct page_table_node *node = heap_alloc(sizeof(*node));
    if (node == NULL)
        return NULL;
    node->level = level;
    if (!compact && !node_allocate_tables(node)) {
        (void)heap_free(node);
        return NULL;
    }
    return node;
}

/* Expand under the tree lock, leaving the reservation intact on failure. */
static bool node_expand(struct page_table_node *node) {
    if (node->table != NULL)
        return true;
    if (!node_allocate_tables(node))
        return false;
    for (size_t index = 0; index < node->populated; ++index) {
        node->owners[index] = node->reservation;
        node->owners[index].offset += index * PAGE_SIZE;
    }
    node->reservation = (struct mapping_owner){0};
    arch_pt_store(&node->parent->table[node->parent_index],
                  arch_pt_table(node->table));
    return true;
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

enum cursor_mode { CURSOR_LOOKUP, CURSOR_CREATE, CURSOR_RESERVE };

static struct page_table_node *cursor_seek(struct page_cursor *cursor,
                                           uint64_t address,
                                           enum cursor_mode mode) {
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
            if (mode == CURSOR_LOOKUP)
                return NULL;
            child = node_create(level, mode == CURSOR_RESERVE &&
                                           level + 1 == ARCH_PT_LEVELS);
            if (child == NULL)
                return NULL;
            child->parent = node;
            child->parent_index = (uint16_t)index;
            node->children[index] = child;
            ++node->populated;
            if (child->table != NULL)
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
    for (struct page_table_node *node = cursor->retired; node != NULL;
         node = node->parent) {
        if (node->table != NULL) {
            arch_user_invalidate(space->asid, 0, USER_LIMIT);
            break;
        }
    }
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
    struct page_table_node *node = cursor_seek(cursor, address, CURSOR_LOOKUP);
    size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    int result = AETHER_NOT_FOUND;
    struct mapping_owner owner = mapping_at(node, index);
    if (owner.memory != NULL) {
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
    struct mapping_owner owner = mapping_at(node, index);
    if (owner.memory != NULL) {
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
    if (node->table == NULL) {
        if (node->reservation.memory != NULL)
            memory_mapping_release(node->reservation.memory, ARCH_PT_ENTRIES,
                                   node->reservation.protections);
        node_free(node);
        return;
    }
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
    space->root = node_create(0, false);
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

static bool mapping_can_defer(const struct memory *memory,
                              uint32_t protections) {
    return protections == 0 || memory->private_anonymous ||
           memory->pager != NULL;
}

/* Record at most one leaf, or one page at the edge of a reservation. */
static int store_mapping(struct page_cursor *cursor, uint64_t address,
                         struct mapping_owner owner, size_t pages) {
    size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    bool reserve = index == 0 && pages >= ARCH_PT_ENTRIES &&
                   mapping_can_defer(owner.memory, owner.protections);
    struct page_table_node *node =
        cursor_seek(cursor, address, reserve ? CURSOR_RESERVE : CURSOR_CREATE);
    if (node == NULL)
        return AETHER_NO_MEMORY;
    if (mapping_at(node, index).memory != NULL)
        return AETHER_EXISTS;
    if (node->table == NULL && reserve) {
        node->reservation = owner;
        node->populated = ARCH_PT_ENTRIES;
        return ARCH_PT_ENTRIES;
    }
    if (!node_expand(node))
        return AETHER_NO_MEMORY;
    node->owners[index] = owner;
    ++node->populated;
    if (owner.protections != 0)
        node_store_page(node, index, owner.memory,
                        memory_entry(cursor->space, owner.memory,
                                     (size_t)(owner.offset / PAGE_SIZE),
                                     owner.protections));
    return 1;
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
        uint64_t flags = spin_lock_irqsave(&destination->tree_lock);
        while (mapped < count) {
            uint64_t position = address + mapped * PAGE_SIZE;
            struct mapping_owner copied = owner;
            copied.memory = memory;
            copied.offset += mapped * PAGE_SIZE;
            int stored =
                store_mapping(&cursor, position, copied, count - mapped);
            if (stored < 0) {
                result = stored;
                break;
            }
            mapped += (size_t)stored;
        }
        spin_unlock_irqrestore(&destination->tree_lock, flags);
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
    if (node->table == NULL)
        return node->populated == 0
                   ? AETHER_OK
                   : clone_pages(destination, clone, node->reservation, base,
                                 ARCH_PT_ENTRIES);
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
    if (node->table == NULL) {
        *address = start > base ? start : base;
        return node->populated == 0;
    }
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
    if (node->table == NULL) {
        *address = start > base ? start : base;
        return node->populated != 0;
    }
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

static bool mapping_protections_valid(uint32_t protections) {
    const uint32_t valid =
        AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE;
    return protections == 0 || ((protections & ~valid) == 0 &&
                                (protections & AETHER_PROT_READ) != 0);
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
            !(segment->memory->private_anonymous
                  ? mapping_protections_valid(segment->protections)
                  : memory_protections_valid(segment->protections)) ||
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
        !mapping_protections_valid(protections) || (replace && !fixed))
        return AETHER_INVALID;
    struct memory *memory = memory_create_anonymous(length);
    if (memory == NULL)
        return AETHER_NO_MEMORY;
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
            struct mapping_owner owner = {
                memory, offset, protections,
                memory->private_anonymous
                    ? AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE
                    : protections};
            int stored =
                store_mapping(&cursor, address + mapped, owner,
                              (segment->length - segment_offset) / PAGE_SIZE);
            if (stored < 0) {
                result = stored;
                break;
            }
            size_t bytes = (size_t)stored * PAGE_SIZE;
            mapped += bytes;
            batch += (unsigned int)stored;
            segment_offset += bytes;
            if (segment_offset == segment->length) {
                ++segment_index;
                segment_offset = 0;
            }
        }
        spin_unlock_irqrestore(&space->tree_lock, flags);
    }
    if (result != AETHER_OK) {
        for (size_t rollback = 0; rollback < mapped;) {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            struct page_table_node *node =
                cursor_seek(&cursor, address + rollback, CURSOR_LOOKUP);
            if (node->table == NULL) {
                node->reservation = (struct mapping_owner){0};
                node->populated = 0;
                rollback += ARCH_PT_ENTRIES * PAGE_SIZE;
            } else {
                size_t index =
                    arch_pt_index(address + rollback, ARCH_PT_LEVELS - 1);
                arch_pt_store(&node->table[index], 0);
                node->owners[index] = (struct mapping_owner){0};
                --node->populated;
                rollback += PAGE_SIZE;
            }
            spin_unlock_irqrestore(&space->tree_lock, flags);
        }
        arch_user_invalidate(space->asid, address, mapped);
        for (size_t index = 0; index < acquired; ++index)
            memory_mapping_release(
                segments[index].memory,
                (unsigned int)(segments[index].length / PAGE_SIZE),
                segments[index].protections);
    } else {
        /* New mappings replace absent entries; remote stale misses recover
         * through demand faults. Revocations above still require a barrier. */
        arch_user_invalidate_local(space->asid, address, length);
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
    uint64_t flags = spin_lock_irqsave(&space->tree_lock);
    uint64_t start = hint != 0 ? hint
                     : space->map_hint != 0
                         ? space->map_hint
                         : ALIGN_DOWN(USER_LIMIT / 2, PAGE_SIZE);
    spin_unlock_irqrestore(&space->tree_lock, flags);
    if (start < PAGE_SIZE)
        start = PAGE_SIZE;
    result = map_in_range(space, start, USER_LIMIT, segments, count, length,
                          address);
    if (result == AETHER_NO_MEMORY && start != PAGE_SIZE)
        result = map_in_range(space, PAGE_SIZE, start, segments, count, length,
                              address);
    if (result == AETHER_OK && hint == 0) {
        flags = spin_lock_irqsave(&space->tree_lock);
        space->map_hint = *address + length;
        if (space->map_hint >= USER_LIMIT)
            space->map_hint = PAGE_SIZE;
        spin_unlock_irqrestore(&space->tree_lock, flags);
    }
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
    struct page_table_node *node = cursor_seek(&cursor, address, CURSOR_LOOKUP);
    size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    struct mapping_owner owner = mapping_at(node, index);
    bool installed =
        node != NULL && node->table != NULL && node->table[index] != 0;
    uint32_t access = installed ? arch_pt_protections(node->table[index]) : 0;
    spin_unlock_irqrestore(&space->tree_lock, flags);
    if (owner.memory == NULL) {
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
        arch_user_invalidate_local(space->asid, address, PAGE_SIZE);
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
        bool pinned = resource_get(&pager->resource);
        page_cursor_close(&cursor);
        if (!pinned)
            return AETHER_FAULT;
        if (!memory_demand(pager, page_index, parked) ||
            page_cursor_open(&cursor, space, address, PAGE_SIZE) != AETHER_OK) {
            resource_put(&pager->resource);
            return AETHER_FAULT;
        }
        flags = spin_lock_irqsave(&space->tree_lock);
        node = cursor_seek(&cursor, address, CURSOR_LOOKUP);
        index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
        owner = mapping_at(node, index);
        installed =
            node != NULL && node->table != NULL && node->table[index] != 0;
        access = installed ? arch_pt_protections(node->table[index]) : 0;
        spin_unlock_irqrestore(&space->tree_lock, flags);
        bool same =
            owner.memory == pager && owner.offset / PAGE_SIZE == page_index;
        resource_put(&pager->resource);
        if (!same || (owner.protections & needed) != needed) {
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
    node = cursor_seek(&cursor, address, CURSOR_LOOKUP);
    index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    /* The range cursor still holds the mapping while its page is installed. */
    if (!node_expand(node)) {
        spin_unlock_irqrestore(&space->tree_lock, flags);
        page_cursor_close(&cursor);
        return AETHER_NO_MEMORY;
    }
    node_store_page(node, index, owner.memory,
                    memory_entry(space, owner.memory,
                                 (size_t)(owner.offset / PAGE_SIZE),
                                 owner.protections));
    spin_unlock_irqrestore(&space->tree_lock, flags);
    /* COW replacement already revoked old aliases. Other CPUs can resolve a
     * stale missing/read-only translation through their own local fault. */
    arch_user_invalidate_local(space->asid, address, PAGE_SIZE);
    page_cursor_close(&cursor);
    return AETHER_OK;
}

static uint64_t leaf_end(uint64_t address) {
    uint64_t span = arch_pt_span(ARCH_PT_LEVELS - 2);
    return ALIGN_DOWN(address, span) + span;
}

static uint64_t mapping_run(const struct page_table_node *node,
                            struct mapping_owner owner, uint64_t address,
                            uint64_t limit) {
    uint64_t end = MIN(leaf_end(address), limit);
    if (node == NULL || node->table == NULL || owner.memory == NULL)
        return end;
    size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    uint64_t next = address + PAGE_SIZE;
    for (; next < end; next += PAGE_SIZE) {
        struct mapping_owner other = node->owners[++index];
        if (other.memory != owner.memory || other.maximum != owner.maximum ||
            other.protections != owner.protections ||
            other.offset != owner.offset + (next - address))
            break;
    }
    return next;
}

static int check_range(struct page_cursor *cursor, uint32_t protections) {
    struct address_space *space = cursor->space;
    for (uint64_t address = cursor->start; address < cursor->end;) {
        uint64_t flags = spin_lock_irqsave(&space->tree_lock);
        struct page_table_node *node =
            cursor_seek(cursor, address, CURSOR_LOOKUP);
        size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
        struct mapping_owner owner = mapping_at(node, index);
        uint64_t next = mapping_run(node, owner, address, cursor->end);
        int result = AETHER_OK;
        if (owner.memory == NULL)
            result = AETHER_NOT_FOUND;
        else if ((protections != 0 && owner.memory->kind == MEMORY_DEVICE) ||
                 (owner.protections & protections) != protections)
            result = AETHER_DENIED;
        spin_unlock_irqrestore(&space->tree_lock, flags);
        if (result != AETHER_OK)
            return result;
        address = next;
    }
    return AETHER_OK;
}

static int expand_reservations(struct page_cursor *cursor, bool partial_only,
                               const uint32_t *protections) {
    const uint64_t span = arch_pt_span(ARCH_PT_LEVELS - 2);
    struct address_space *space = cursor->space;
    for (uint64_t address = cursor->start; address < cursor->end;) {
        uint64_t end = leaf_end(address);
        if (!partial_only || MIN(end, cursor->end) - address != span) {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            struct page_table_node *node =
                cursor_seek(cursor, address, CURSOR_LOOKUP);
            bool unchanged = node != NULL && node->table == NULL &&
                             protections != NULL &&
                             node->reservation.protections == *protections;
            bool ready = node != NULL && (unchanged || node_expand(node));
            spin_unlock_irqrestore(&space->tree_lock, flags);
            if (!ready)
                return AETHER_NO_MEMORY;
        }
        address = end;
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
    bool defer = mapping_can_defer(memory, protections);
    if (existing) {
        result = check_range(&cursor, 0);
        if (result == AETHER_OK)
            result = expand_reservations(&cursor, defer, NULL);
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
            bool reserve = defer && position == first_leaf + i * leaf_span &&
                           address + length - position >= leaf_span;
            struct page_table_node *node = cursor_seek(
                &cursor, position, reserve ? CURSOR_RESERVE : CURSOR_CREATE);
            if (node != NULL && (reserve || node_expand(node))) {
                /* A cursor normally prunes empty leaves when it moves on. */
                ++node->users;
                leaves[retained++] = node;
            } else
                result = AETHER_NO_MEMORY;
            spin_unlock_irqrestore(&space->tree_lock, flags);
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
            (void)cursor_seek(&cursor, position, CURSOR_LOOKUP);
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
        uint64_t leaf_flags = spin_lock_irqsave(&space->tree_lock);
        struct page_table_node *leaf =
            cursor_seek(&cursor, address + replaced, CURSOR_LOOKUP);
        if (leaf->table == NULL) {
            struct mapping_owner owner = leaf->reservation;
            leaf->reservation = (struct mapping_owner){
                memory, offset + replaced, protections,
                memory->private_anonymous
                    ? AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE
                    : protections};
            leaf->populated = ARCH_PT_ENTRIES;
            spin_unlock_irqrestore(&space->tree_lock, leaf_flags);
            if (owner.memory != NULL)
                memory_mapping_release(owner.memory, ARCH_PT_ENTRIES,
                                       owner.protections);
            replaced += ARCH_PT_ENTRIES * PAGE_SIZE;
            continue;
        }
        spin_unlock_irqrestore(&space->tree_lock, leaf_flags);
        bool revoke = false;
        while (replaced < length && count < UNMAP_BATCH) {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            struct page_table_node *node =
                cursor_seek(&cursor, address + replaced, CURSOR_LOOKUP);
            if (node->table == NULL) {
                spin_unlock_irqrestore(&space->tree_lock, flags);
                break;
            }
            size_t index =
                arch_pt_index(address + replaced, ARCH_PT_LEVELS - 1);
            retired[count++] = node->owners[index];
            if (node->table[index] != 0) {
                revoke = true;
                arch_pt_store(&node->table[index], 0);
            }
            spin_unlock_irqrestore(&space->tree_lock, flags);
            replaced += PAGE_SIZE;
        }
        if (revoke)
            arch_user_invalidate(space->asid, address + start,
                                 replaced - start);
        bool install = false;
        for (size_t position = start; position < replaced;
             position += PAGE_SIZE) {
            uint64_t flags = spin_lock_irqsave(&space->tree_lock);
            struct page_table_node *node =
                cursor_seek(&cursor, address + position, CURSOR_LOOKUP);
            size_t index =
                arch_pt_index(address + position, ARCH_PT_LEVELS - 1);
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
            arch_pte_t entry = memory_entry(
                space, memory, (offset + position) / PAGE_SIZE, protections);
            if (entry != 0) {
                install = true;
                node_store_page(node, index, memory, entry);
            }
            spin_unlock_irqrestore(&space->tree_lock, flags);
        }
        if (install)
            arch_user_invalidate_local(space->asid, address + start,
                                       replaced - start);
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

static struct mapping_owner protect_owner(struct page_cursor *cursor,
                                          uint64_t address, uint64_t *next) {
    struct address_space *space = cursor->space;
    uint64_t flags = spin_lock_irqsave(&space->tree_lock);
    struct page_table_node *node = cursor_seek(cursor, address, CURSOR_LOOKUP);
    size_t index = arch_pt_index(address, ARCH_PT_LEVELS - 1);
    struct mapping_owner owner = mapping_at(node, index);
    *next = mapping_run(node, owner, address, cursor->end);
    spin_unlock_irqrestore(&space->tree_lock, flags);
    return owner;
}

int address_space_protect(struct address_space *space, uint64_t address,
                          size_t length, uint32_t protections) {
    if (!mapping_range_valid(address, length) ||
        !mapping_protections_valid(protections))
        return AETHER_INVALID;
    struct page_cursor cursor;
    int result = page_cursor_open(&cursor, space, address, length);
    if (result != AETHER_OK)
        return result;
    /* Validate the whole range before changing any permissions. Anonymous
     * backing stays private; changing access never copies or unseals pages. */
    uint64_t next;
    for (uint64_t position = address; position < cursor.end; position = next) {
        struct mapping_owner owner = protect_owner(&cursor, position, &next);
        if (owner.memory == NULL) {
            result = AETHER_NOT_FOUND;
            break;
        }
        if ((protections & owner.maximum) != protections) {
            result = AETHER_DENIED;
            break;
        }
    }

    if (result == AETHER_OK)
        result = expand_reservations(&cursor, true, &protections);
    uint64_t acquired = address;
    for (; result == AETHER_OK && acquired < cursor.end; acquired = next) {
        struct mapping_owner owner = protect_owner(&cursor, acquired, &next);
        if (owner.protections == protections)
            continue;
        unsigned int pages = (unsigned int)((next - acquired) / PAGE_SIZE);
        result = memory_mapping_acquire(owner.memory, pages, protections);
        if (result != AETHER_OK)
            break;
    }
    if (result != AETHER_OK) {
        for (uint64_t position = address; position < acquired;
             position = next) {
            struct mapping_owner owner =
                protect_owner(&cursor, position, &next);
            if (owner.protections != protections) {
                unsigned int pages =
                    (unsigned int)((next - position) / PAGE_SIZE);
                memory_mapping_release(owner.memory, pages, protections);
            }
        }
        page_cursor_close(&cursor);
        return result;
    }
    for (uint64_t at = address; at < cursor.end; at = next) {
        uint64_t flags = spin_lock_irqsave(&space->tree_lock);
        struct page_table_node *node = cursor_seek(&cursor, at, CURSOR_LOOKUP);
        size_t index = arch_pt_index(at, ARCH_PT_LEVELS - 1);
        struct mapping_owner owner = mapping_at(node, index);
        next = mapping_run(node, owner, at, cursor.end);
        if (owner.protections == protections) {
            spin_unlock_irqrestore(&space->tree_lock, flags);
            continue;
        }
        unsigned int pages = (unsigned int)((next - at) / PAGE_SIZE);
        bool revoke = false;
        bool install = false;
        if (node->table == NULL) {
            node->reservation.protections = protections;
        } else {
            size_t first = (size_t)(owner.offset / PAGE_SIZE);
            for (size_t page = 0; page < pages; ++page, ++index) {
                if (page != 0 && page % UNMAP_BATCH == 0) {
                    spin_unlock_irqrestore(&space->tree_lock, flags);
                    flags = spin_lock_irqsave(&space->tree_lock);
                }
                node->owners[index].protections = protections;
                arch_pte_t entry =
                    protections == 0 ? 0
                                     : memory_entry(space, owner.memory,
                                                    first + page, protections);
                revoke |= node->table[index] != 0;
                if (node->table[index] == entry)
                    continue;
                install |= entry != 0;
                node_store_page(node, index, owner.memory, entry);
            }
        }
        spin_unlock_irqrestore(&space->tree_lock, flags);
        if (revoke)
            arch_user_invalidate(space->asid, at, next - at);
        else if (install)
            arch_user_invalidate_local(space->asid, at, next - at);
        memory_mapping_release(owner.memory, pages, owner.protections);
    }
    page_cursor_close(&cursor);
    return AETHER_OK;
}

int address_space_discard(struct address_space *space, uint64_t address,
                          size_t length) {
    if (length == 0 || ((address | length) & (PAGE_SIZE - 1)) != 0)
        return AETHER_INVALID;
    if (address < PAGE_SIZE || !range_valid(address, length, USER_LIMIT))
        return AETHER_NOT_FOUND;
    struct page_cursor cursor;
    int result = page_cursor_open(&cursor, space, address, length);
    if (result != AETHER_OK)
        return result;
    result = check_range(&cursor, 0);
    if (result != AETHER_OK) {
        page_cursor_close(&cursor);
        return result;
    }
    void *local[UNMAP_BATCH];
    void **retired =
        length / PAGE_SIZE > ARRAY_SIZE(local) ? page_alloc(0) : NULL;
    size_t capacity =
        retired != NULL ? PAGE_SIZE / sizeof(*retired) : ARRAY_SIZE(local);
    if (retired == NULL)
        retired = local;
    for (uint64_t at = address; at < cursor.end;) {
        size_t count = 0;
        uint64_t start = at;
        bool invalidate = false;
        uint64_t flags = spin_lock_irqsave(&space->tree_lock);
        struct page_table_node *node = cursor_seek(&cursor, at, CURSOR_LOOKUP);
        size_t index = arch_pt_index(at, ARCH_PT_LEVELS - 1);
        struct mapping_owner owner = mapping_at(node, index);
        uint64_t end = mapping_run(node, owner, at, cursor.end);
        size_t pages = memory_take_private_pages(
            owner.memory, (size_t)(owner.offset / PAGE_SIZE),
            (size_t)((end - at) / PAGE_SIZE), retired, capacity, &count);
        if (node->table != NULL)
            for (size_t page = 0; page < pages; ++page, ++index) {
                if (node->table[index] == 0)
                    continue;
                invalidate = true;
                arch_pt_store(&node->table[index], 0);
            }
        at += pages * PAGE_SIZE;
        spin_unlock_irqrestore(&space->tree_lock, flags);
        if (invalidate)
            arch_user_invalidate(space->asid, start, at - start);
        for (size_t page = 0; page < count; ++page)
            (void)page_free(retired[page]);
    }
    if (retired != local)
        (void)page_free(retired);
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
    if (result == AETHER_OK)
        result = expand_reservations(&cursor, true, NULL);
    if (result != AETHER_OK) {
        page_cursor_close(&cursor);
        return result;
    }
    for (size_t offset = 0; offset < length;) {
        struct retired_mapping {
            struct memory *memory;
            uint32_t protections;
            unsigned int pages;
        } retired[UNMAP_BATCH];
        size_t count = 0;
        size_t start = offset;
        bool invalidate = false;
        uint64_t flags = spin_lock_irqsave(&space->tree_lock);
        struct page_table_node *node =
            cursor_seek(&cursor, address + offset, CURSOR_LOOKUP);
        if (node->table == NULL) {
            struct mapping_owner owner = node->reservation;
            node->reservation = (struct mapping_owner){0};
            node->populated = 0;
            spin_unlock_irqrestore(&space->tree_lock, flags);
            memory_mapping_release(owner.memory, ARCH_PT_ENTRIES,
                                   owner.protections);
            offset += ARCH_PT_ENTRIES * PAGE_SIZE;
            continue;
        }
        while (offset < length && offset - start < MAP_BATCH * PAGE_SIZE) {
            node = cursor_seek(&cursor, address + offset, CURSOR_LOOKUP);
            if (node->table == NULL)
                break;
            size_t index = arch_pt_index(address + offset, ARCH_PT_LEVELS - 1);
            struct mapping_owner owner = node->owners[index];
            if (count == 0 || retired[count - 1].memory != owner.memory ||
                retired[count - 1].protections != owner.protections) {
                if (count == ARRAY_SIZE(retired))
                    break;
                retired[count++] = (struct retired_mapping){
                    owner.memory, owner.protections, 0};
            }
            ++retired[count - 1].pages;
            if (node->table[index] != 0) {
                invalidate = true;
                arch_pt_store(&node->table[index], 0);
            }
            node->owners[index] = (struct mapping_owner){0};
            --node->populated;
            offset += PAGE_SIZE;
        }
        spin_unlock_irqrestore(&space->tree_lock, flags);
        if (invalidate)
            arch_user_invalidate(space->asid, address + start, offset - start);
        for (size_t index = 0; index < count; ++index)
            memory_mapping_release(retired[index].memory, retired[index].pages,
                                   retired[index].protections);
    }
    uint64_t flags = spin_lock_irqsave(&space->tree_lock);
    if (space->map_hint != 0 && address < space->map_hint)
        space->map_hint = address;
    spin_unlock_irqrestore(&space->tree_lock, flags);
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
            struct mapping_owner owner = mapping_at(node, index);
            int result = AETHER_NOT_FOUND;
            void *page = NULL;
            size_t offset = 0;
            struct memory *locked = NULL;
            uint64_t memory_flags = 0;
            if (LIKELY(owner.memory != NULL)) {
                uint32_t needed = write ? AETHER_PROT_WRITE : AETHER_PROT_READ;
                result = AETHER_DENIED;
                if (LIKELY((owner.protections & needed) == needed &&
                           owner.memory->kind != MEMORY_DEVICE)) {
                    offset = (size_t)(owner.offset + user % PAGE_SIZE);
                    locked = owner.memory;
                    memory_flags = spin_lock_irqsave(&locked->lock);
                    page = memory_page_peek(locked, offset / PAGE_SIZE);
                    if (write &&
                        (memory_page_protections(locked, offset / PAGE_SIZE,
                                                 owner.protections) &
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
