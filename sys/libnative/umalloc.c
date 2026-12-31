#include <aether/umalloc.h>

#include <aether/info.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

/* What the heap is made of: blocks, and the chunks the kernel gave for them. */
#define UMALLOC_ALIGN 16U

/* How much to ask the kernel for at a time, under the size a single request
 * needs. */
#define UMALLOC_CHUNK (64U * 1024U)

struct ublock {
    size_t size;
    bool free;
    struct ublock *previous;
    struct ublock *next;
};

struct free_links {
    struct ublock *previous;
    struct ublock *next;
};

_Static_assert(sizeof(struct free_links) <= UMALLOC_ALIGN,
               "a free payload must hold its list links");

/* The head of a chunk. It is aligned like a payload so that the block after
 * it is too, on an ABI whose handles are wider than its pointers. */
struct uchunk {
    aether_handle_t memory;
    uintptr_t mapping;
    size_t size;
    size_t reserved;
    struct ublock block;
} __attribute__((aligned(UMALLOC_ALIGN)));

_Static_assert(sizeof(struct ublock) % UMALLOC_ALIGN == 0,
               "a block's payload must be aligned like the block is");
_Static_assert(
    _Alignof(struct uchunk) >= UMALLOC_ALIGN,
    "the first object in a chunk must be aligned like the mapping is");

/* The first block there is: the sentinel at the head of the newest chunk.
 * Every other block is reached from it. */
static struct ublock *heap;
#define FREE_BINS (sizeof(size_t) * 8U)
static struct ublock *available[FREE_BINS];
static size_t mapped;
static size_t page;

/* Everything above is reached through the public calls only, and the public
 * calls take this first -- so the list is walked by one thread at a time. */
static struct ulock heap_lock = ULOCK_INITIALIZER;

static size_t page_size(void) {
    if (page != 0)
        return page;
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info))
        return 0;
    page = info.page_size;
    return page;
}

static size_t round_up(size_t value, size_t unit) {
    return (value + unit - 1) & ~(unit - 1);
}

/* The room a request of `size` bytes takes, or zero when no request could
 * satisfy it. */
static size_t wanted_for(size_t size) {
    if (size == 0)
        size = 1;
    if (size > (size_t)-1 - UMALLOC_ALIGN - sizeof(struct ublock) -
                   sizeof(struct uchunk))
        return 0;
    return round_up(size, UMALLOC_ALIGN);
}

static struct free_links *links(struct ublock *block) {
    return (void *)((uint8_t *)block + sizeof(*block));
}

static size_t free_bin(size_t size) {
    size_t bin = 0;
    while ((size >>= 1) != 0)
        ++bin;
    return bin;
}

static void free_insert(struct ublock *block) {
    size_t bin = free_bin(block->size);
    *links(block) =
        (struct free_links){.previous = NULL, .next = available[bin]};
    if (available[bin] != NULL)
        links(available[bin])->previous = block;
    available[bin] = block;
    block->free = true;
}

static void free_remove(struct ublock *block) {
    struct free_links entry = *links(block);
    if (entry.previous != NULL)
        links(entry.previous)->next = entry.next;
    else
        available[free_bin(block->size)] = entry.next;
    if (entry.next != NULL)
        links(entry.next)->previous = entry.previous;
    block->free = false;
}

/* Ask the kernel for a chunk with room for one block of `needed` bytes, and
 * chain it in front of the chunks already there. */
static bool grow(size_t needed) {
    size_t unit = page_size();
    if (unit == 0)
        return false;
    if (needed > SIZE_MAX - sizeof(struct uchunk) - 2 * sizeof(struct ublock))
        return false;
    /* Room for the chunk header, the block this call is making, and the
     * sentinel that closes the chunk -- three objects, not two. */
    size_t wanted = sizeof(struct uchunk) + needed + 2 * sizeof(struct ublock);
    if (wanted < UMALLOC_CHUNK)
        wanted = UMALLOC_CHUNK;
    if (wanted > SIZE_MAX - (unit - 1))
        return false;
    size_t size = round_up(wanted, unit);
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return false;
    int64_t mapping = aether_map_any(0, (uint64_t)memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapping < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        return false;
    }
    struct uchunk *chunk = (struct uchunk *)(uintptr_t)mapping;
    struct ublock *first = (struct ublock *)((uint8_t *)chunk + sizeof(*chunk));
    struct ublock *last =
        (struct ublock *)((uint8_t *)chunk + size - sizeof(struct ublock));
    /* The handle is kept rather than destroyed: it is what the memory the
     * mappings were made from is named by, and a name that is let go of while
     * the memory is still mapped is a question about the kernel's rules rather
     * than about this file. */
    chunk->memory = (aether_handle_t)memory;
    chunk->mapping = (uintptr_t)mapping;
    chunk->size = size;
    chunk->block = (struct ublock){
        .size = 0, .free = false, .previous = NULL, .next = first};
    /* The one block a fresh chunk holds stops where the sentinel begins: both
     * headers are inside the mapping, so what is left for the block is the
     * chunk less the header, less the two headers. */
    *first = (struct ublock){.size = size - sizeof(*chunk) -
                                     2 * sizeof(struct ublock),
                             .free = false,
                             .previous = &chunk->block,
                             .next = last};
    *last = (struct ublock){
        .size = 0, .free = false, .previous = first, .next = heap};
    if (heap != NULL)
        heap->previous = last;
    heap = &chunk->block;
    mapped += size;
    free_insert(first);
    return true;
}

/* Join a block with its physical successor, unlinking free storage first. */
static void absorb(struct ublock *block) {
    struct ublock *next = block->next;
    if (next->free)
        free_remove(next);
    block->size += sizeof(struct ublock) + next->size;
    block->next = next->next;
    if (block->next != NULL)
        block->next->previous = block;
}

/* Cut a block down to `size`, leaving what is left over as a block of its own.
 */
static void split(struct ublock *block, size_t size) {
    size_t excess = block->size - size;
    if (excess < sizeof(struct ublock) + UMALLOC_ALIGN)
        return;
    struct ublock *rest =
        (struct ublock *)((uint8_t *)block + sizeof(struct ublock) + size);
    rest->size = excess - sizeof(struct ublock);
    rest->free = false;
    rest->previous = block;
    rest->next = block->next;
    if (rest->next != NULL)
        rest->next->previous = rest;
    block->next = rest;
    block->size = size;
    if (rest->next != NULL && rest->next->free)
        absorb(rest);
    free_insert(rest);
}

/* The lock is taken by the four public calls and by nothing else, so the three
 * below are the whole of the allocator and each of them may call the others. */
static void *take(size_t size);
static void give(void *pointer);

static void *take(size_t size) {
    size_t wanted = wanted_for(size);
    if (wanted == 0)
        return NULL;
    for (size_t bin = free_bin(wanted); bin < FREE_BINS; ++bin) {
        for (struct ublock *block = available[bin]; block != NULL;
             block = links(block)->next) {
            if (block->size < wanted)
                continue;
            free_remove(block);
            split(block, wanted);
            return (uint8_t *)block + sizeof(struct ublock);
        }
    }
    /* Nothing that is already mapped is big enough, so the next block comes
     * from a chunk that does not exist yet -- which is grown to hold this one
     * request and then asked again for it. */
    if (!grow(wanted))
        return NULL;
    return take(size);
}

static void give(void *pointer) {
    if (pointer == NULL)
        return;
    struct ublock *block =
        (struct ublock *)((uint8_t *)pointer - sizeof(struct ublock));
    /* The block after first and then the one before: each join is only correct
     * while the two blocks are neighbours, and joining forward before joining
     * back is what keeps them so. */
    if (block->next != NULL && block->next->free)
        absorb(block);
    if (block->previous != NULL && block->previous->free) {
        block = block->previous;
        free_remove(block);
        absorb(block);
    }
    /* A coalesced chunk can return its resident pages to the kernel. Keep one
     * small chunk hot, but do not retain temporary exec and I/O allocations. */
    if (block->previous != NULL && block->previous->size == 0 &&
        block->next != NULL && block->next->size == 0) {
        struct uchunk *chunk = (void *)((uint8_t *)block->previous -
                                        offsetof(struct uchunk, block));
        if (chunk->size > UMALLOC_CHUNK || mapped > chunk->size) {
            struct ublock *before = chunk->block.previous;
            struct ublock *after = block->next->next;
            if (before != NULL)
                before->next = after;
            else
                heap = after;
            if (after != NULL)
                after->previous = before;
            aether_handle_t memory = chunk->memory;
            uintptr_t mapping = chunk->mapping;
            size_t size = chunk->size;
            mapped -= size;
            (void)aether_unmap(0, mapping, size);
            (void)aether_destroy_handle(memory);
            return;
        }
    }
    free_insert(block);
}

void *umalloc(size_t size) {
    ulock_lock(&heap_lock);
    void *block = take(size);
    ulock_unlock(&heap_lock);
    return block;
}

void *umemalign(size_t alignment, size_t size) {
    if (!alignment || (alignment & (alignment - 1)))
        return NULL;
    if (alignment <= UMALLOC_ALIGN)
        return umalloc(size);
    size_t wanted = wanted_for(size);
    const size_t prefix = sizeof(struct ublock) + UMALLOC_ALIGN;
    if (!wanted || wanted > SIZE_MAX - alignment - prefix)
        return NULL;

    ulock_lock(&heap_lock);
    void *allocation = take(wanted + alignment + prefix);
    if (allocation) {
        struct ublock *block = (struct ublock *)allocation - 1;
        if ((uintptr_t)allocation & (alignment - 1)) {
            size_t padding =
                prefix + (-(uintptr_t)((uint8_t *)allocation + prefix) &
                          (alignment - 1));
            split(block, padding - sizeof(*block));
            struct ublock *aligned = block->next;
            free_remove(aligned);
            give(allocation);
            block = aligned;
            allocation = aligned + 1;
        }
        split(block, wanted);
    }
    ulock_unlock(&heap_lock);
    return allocation;
}

void *ucalloc(size_t count, size_t size) {
    if (count != 0 && size > (size_t)-1 / count)
        return NULL;
    size_t total = count * size;
    ulock_lock(&heap_lock);
    void *block = take(total);
    if (block != NULL)
        memset(block, 0, total);
    ulock_unlock(&heap_lock);
    return block;
}

void *urealloc(void *pointer, size_t size) {
    if (size == 0) {
        ufree(pointer);
        return NULL;
    }
    /* How much room the request takes is a fact about the number, not about
     * the heap, so it is worked out before anything is locked. */
    size_t wanted = wanted_for(size);
    if (wanted == 0)
        return NULL;
    ulock_lock(&heap_lock);
    void *result = NULL;
    if (pointer == NULL) {
        result = take(size);
    } else {
        struct ublock *block =
            (struct ublock *)((uint8_t *)pointer - sizeof(struct ublock));
        if (block->size >= wanted) {
            /* The room is already there, and what is not wanted is given back
             * to the heap rather than kept. */
            split(block, wanted);
            result = pointer;
        } else if (block->next != NULL && block->next->free &&
                   block->size + sizeof(struct ublock) + block->next->size >=
                       wanted) {
            /* Room that is short is made up for by the block after it when that
             * block is free: growing in place is worth doing because the
             * alternative is copying everything the caller had. */
            absorb(block);
            split(block, wanted);
            result = pointer;
        } else {
            result = take(size);
            if (result != NULL) {
                memcpy(result, pointer, block->size);
                give(pointer);
            }
        }
    }
    ulock_unlock(&heap_lock);
    return result;
}

void ufree(void *pointer) {
    ulock_lock(&heap_lock);
    give(pointer);
    ulock_unlock(&heap_lock);
}

void umalloc_stats(struct umalloc_stats *stats) {
    ulock_lock(&heap_lock);
    size_t held = 0;
    size_t count = 0;
    for (struct ublock *block = heap; block != NULL; block = block->next) {
        /* A sentinel is not free and is not a block anyone holds; it is told
         * apart by having no room, which no live block can have. */
        if (block->free || block->size == 0)
            continue;
        held += block->size;
        ++count;
    }
    *stats = (struct umalloc_stats){
        .mapped = mapped, .in_use = held, .blocks = count};
    ulock_unlock(&heap_lock);
}
