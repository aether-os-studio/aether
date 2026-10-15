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
    void **pages;
    struct memory_pages *retired;
    enum memory_kind kind;
    bool clone_shared;
    bool private_anonymous;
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
    struct memory *dma_next;
    struct channel *pager;
    uint64_t pager_cookie;
    unsigned char *page_queued;
    unsigned char *page_filled;
    struct wait_source page_waiters;
    _Atomic uint64_t page_sequence;
    _Atomic uint32_t page_closed;
};

struct memory *memory_create(size_t size, uint32_t protections);
struct memory *memory_private(struct memory *source);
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
