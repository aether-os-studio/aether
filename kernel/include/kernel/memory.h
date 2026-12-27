#ifndef KERNEL_MEMORY_H
#define KERNEL_MEMORY_H

#include <kernel/resource.h>
#include <kernel/spinlock.h>
#include <kernel/wait.h>

enum memory_kind {
    MEMORY_PAGED,
    MEMORY_DEVICE_AUTHORITY,
    MEMORY_DEVICE,
    MEMORY_DEVICE_PORT,
    MEMORY_DMA
};

struct device;
struct device_dma_domain;

/* A pages array this object has outgrown. */
struct memory_pages {
    void **pages;
    struct memory_pages *next;
};

#define MEMORY_RECORD_PAGES 128U

/* One stretch of device memory that a DMA object is made of. */
struct dma_run {
    uint64_t address;
    uint64_t length;
};

struct memory {
    struct resource resource;
    size_t size;
    uint32_t protections;
    struct spinlock lock;
    unsigned int writable_mappings;
    unsigned int futex_guards;
    void **pages;
    struct memory_pages *retired;
    enum memory_kind kind;
    bool clone_shared;
    bool private_anonymous;
    _Atomic bool cow;
    /* Snapshot revocation is needed only after installing writable PTEs. */
    bool writable_translations;
    unsigned int cow_refreshes;
    /* Conservative resident-space filter; stale bits only add refresh work. */
    _Atomic uint32_t resident_spaces[4];
    /* Large objects allocate page records only in touched chunks. The format
     * stays fixed across resize so readers of retired directories stay valid.
     */
    bool sparse;
    /* Immutable file contents supplied by a pager, before private writes. */
    struct memory *backing;
    struct device *device;
    struct device_dma_domain *dma_domain;
    /* The first run's address, which is what a memory is *named* by when it
     * travels: two programs holding the same object hold different handles to
     * it, and the address the device gave it is the one thing both can be told
     * and agree on. */
    uint64_t dma_address;
    struct dma_run *dma_runs;
    size_t dma_run_count;
    uint64_t physical;
    /* A slice borrows its pages from this object and holds it open. */
    struct memory *slice_source;
    uint32_t slice_cache;
    struct memory *dma_next;
    struct channel *pager;
    uint64_t pager_cookie;
    unsigned char *page_state;
    struct wait_source page_waiters;
    _Atomic uint64_t page_sequence;
    _Atomic uint32_t page_closed;
};

/* Look up an owned page without following backing objects. Sparse directories
 * may be inspected before taking the object lock; publish them with release. */
static inline void *memory_page_owned(const struct memory *memory,
                                      size_t index) {
    void **records = __atomic_load_n(&memory->pages, __ATOMIC_ACQUIRE);
    if (memory->sparse) {
        records = __atomic_load_n(&records[index / MEMORY_RECORD_PAGES],
                                  __ATOMIC_ACQUIRE);
        if (records == NULL)
            return NULL;
        index %= MEMORY_RECORD_PAGES;
    }
    return __atomic_load_n(&records[index], __ATOMIC_ACQUIRE);
}

/* Prepare records before transferring ownership of the firmware archive. */
bool memory_take_initramfs(struct memory *memory, uint64_t base, size_t size);

struct memory *memory_create(size_t size, uint32_t protections);
/* Private address-space backing has no transferable memory capability. */
struct memory *memory_create_anonymous(size_t size);
struct memory *memory_private(struct memory *source);
struct memory *memory_snapshot(struct memory *source);
struct memory *memory_view(struct memory *source, size_t source_offset,
                           size_t file_size, size_t total, size_t prefix,
                           uint32_t protections);
/* Called with memory->lock held when inspecting or installing a PTE. */
void *memory_page_peek(struct memory *memory, size_t index);
uint32_t memory_page_protections(struct memory *memory, size_t index,
                                 uint32_t protections);
/* Read without creating a private copy of a file or fork-shared page. */
void *memory_page_read(struct memory *memory, size_t index);
/* Detach a private mapping's page. The caller retires its translation. */
size_t memory_take_private_pages(struct memory *memory, size_t first,
                                 size_t pages, void **retired, size_t capacity,
                                 size_t *count);
/* Copy within a single page while serializing with COW snapshots. */
int memory_read_fragment(struct memory *memory, size_t index, size_t offset,
                         void *destination, size_t length);
int memory_write_fragment(struct memory *memory, size_t index, size_t offset,
                          const void *source, size_t length);
bool memory_protections_valid(uint32_t protections);
int memory_seal(struct memory *memory);
/* Make a memory object larger, in place, keeping its identity and its pages.
 * A size no larger than the one it already has is not an error. */
int memory_resize(struct memory *memory, size_t size);
int memory_copy(struct memory *source, uint64_t source_offset,
                struct memory *destination, uint64_t destination_offset,
                size_t length);

/* The page at this index, made real first if it is not yet. */
void *memory_page(struct memory *memory, size_t index);

/* Every page of the object made real, for the boundaries where a hole is not
 * something the other side can be told about -- a device that will read the
 * memory, or a copy that must be able to see the whole of it. */
int memory_materialise(struct memory *memory);

/* Whether the page has been touched, without touching it. */
bool memory_page_present(const struct memory *memory, size_t index);

/* Hand a paged object's faults to a pager. */
int memory_set_pager(struct memory *memory, struct channel *pager,
                     uint64_t cookie);

/* Whether a page of a paged object has arrived. A page of an object with no
 * pager is always "supplied": the kernel makes it when it is touched. */
bool memory_page_supplied(const struct memory *memory, size_t index);

/* Say that pages have arrived, and wake the faults waiting on them. */
void memory_supply(struct memory *memory, size_t index, size_t count);

/* Ask the pager for a page and wait until it arrives. False when the pager is
 * gone or the wait was interrupted -- the fault is then the program's own. */
bool memory_demand(struct memory *memory, size_t index, bool *parked);

int memory_mapping_acquire(struct memory *memory, unsigned int pages,
                           uint32_t protections);
void memory_mapping_release(struct memory *memory, unsigned int pages,
                            uint32_t protections);

#endif
