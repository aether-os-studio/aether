#include <kernel/heap.h>
#include <kernel/page.h>
#include <kernel/spinlock.h>

#define HEAP_MAGIC UINT32_C(0x48504145)
#define HEAP_HEADER_SIZE 64
#define HEAP_CLASS_COUNT 5
#define HEAP_LARGE_CLASS UINT16_MAX

struct heap_slab {
    struct heap_slab *next;
    struct heap_slab *previous;
    uint64_t used;
    uint32_t magic;
    uint16_t class;
    uint16_t capacity;
};

_Static_assert(sizeof(struct heap_slab) <= HEAP_HEADER_SIZE,
               "slab header size");

static struct heap_slab *partial[HEAP_CLASS_COUNT];
static struct spinlock heap_lock;

static void slab_insert(struct heap_slab *slab) {
    slab->previous = NULL;
    slab->next = partial[slab->class];
    if (slab->next != NULL)
        slab->next->previous = slab;
    partial[slab->class] = slab;
}

static void slab_remove(struct heap_slab *slab) {
    if (slab->previous != NULL)
        slab->previous->next = slab->next;
    else
        partial[slab->class] = slab->next;
    if (slab->next != NULL)
        slab->next->previous = slab->previous;
}

void *heap_alloc(size_t size) {
    if (size == 0 || size > SIZE_MAX - HEAP_HEADER_SIZE)
        return NULL;
    unsigned int class = 0;
    while (class < HEAP_CLASS_COUNT && size > ((size_t)64 << class))
        ++class;
    if (class == HEAP_CLASS_COUNT) {
        unsigned int order = 0;
        while (order < PAGE_MAX_ORDER &&
               ((size_t)PAGE_SIZE << order) < size + HEAP_HEADER_SIZE)
            ++order;
        if (((size_t)PAGE_SIZE << order) < size + HEAP_HEADER_SIZE)
            return NULL;
        struct heap_slab *slab = page_alloc(order);
        if (slab == NULL)
            return NULL;
        slab->magic = HEAP_MAGIC;
        slab->class = HEAP_LARGE_CLASS;
        return (char *)slab + HEAP_HEADER_SIZE;
    }
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    struct heap_slab *slab = partial[class];
    size_t capacity = (size_t)64 << class;
    if (slab == NULL) {
        slab = page_alloc(0);
        if (slab == NULL) {
            spin_unlock_irqrestore(&heap_lock, flags);
            return NULL;
        }
        slab->magic = HEAP_MAGIC;
        slab->class = (uint16_t)class;
        slab->capacity = (uint16_t)((PAGE_SIZE - HEAP_HEADER_SIZE) / capacity);
        slab_insert(slab);
    }
    uint64_t valid = (UINT64_C(1) << slab->capacity) - 1;
    unsigned int index = (unsigned int)__builtin_ctzll(valid & ~slab->used);
    slab->used |= UINT64_C(1) << index;
    if (slab->used == valid)
        slab_remove(slab);
    void *allocation = (char *)slab + HEAP_HEADER_SIZE + index * capacity;
    spin_unlock_irqrestore(&heap_lock, flags);
    memset(allocation, 0, capacity);
    return allocation;
}

bool heap_free(void *allocation) {
    if (allocation == NULL)
        return true;
    struct heap_slab *slab =
        (void *)ALIGN_DOWN((uintptr_t)allocation, PAGE_SIZE);
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    if (slab->magic != HEAP_MAGIC) {
        spin_unlock_irqrestore(&heap_lock, flags);
        return false;
    }
    size_t offset = (uintptr_t)allocation - (uintptr_t)slab;
    if (slab->class == HEAP_LARGE_CLASS) {
        if (offset != HEAP_HEADER_SIZE) {
            spin_unlock_irqrestore(&heap_lock, flags);
            return false;
        }
        slab->magic = 0;
        spin_unlock_irqrestore(&heap_lock, flags);
        return page_free(slab);
    }
    if (slab->class >= HEAP_CLASS_COUNT || offset < HEAP_HEADER_SIZE) {
        spin_unlock_irqrestore(&heap_lock, flags);
        return false;
    }
    size_t capacity = (size_t)64 << slab->class;
    size_t index = (offset - HEAP_HEADER_SIZE) / capacity;
    if ((offset - HEAP_HEADER_SIZE) % capacity != 0 ||
        index >= slab->capacity || (slab->used & (UINT64_C(1) << index)) == 0) {
        spin_unlock_irqrestore(&heap_lock, flags);
        return false;
    }
    uint64_t valid = (UINT64_C(1) << slab->capacity) - 1;
    if (slab->used == valid)
        slab_insert(slab);
    slab->used &= ~(UINT64_C(1) << index);
    bool empty = slab->used == 0;
    if (empty) {
        slab_remove(slab);
        slab->magic = 0;
    }
    spin_unlock_irqrestore(&heap_lock, flags);
    return !empty || page_free(slab);
}
