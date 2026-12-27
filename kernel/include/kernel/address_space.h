#ifndef KERNEL_ADDRESS_SPACE_H
#define KERNEL_ADDRESS_SPACE_H

#include <arch/pagetable.h>
#include <kernel/memory.h>

struct address_space;
struct page_table_node;
struct resource_clone;

struct page_cursor {
    struct address_space *space;
    struct page_cursor *next;
    struct page_table_node *path[ARCH_PT_MAX_LEVELS];
    struct page_table_node *retired;
    uint64_t start;
    uint64_t end;
    uint64_t position;
};

struct page_mapping {
    struct memory *memory;
    size_t offset;
    uint32_t protections;
};

struct memory_segment {
    struct memory *memory;
    size_t offset;
    size_t length;
    uint32_t protections;
};

struct address_space *address_space_create(void);
struct address_space *address_space_clone(struct address_space *source,
                                          struct resource_clone *clone,
                                          int *error);
struct resource *address_space_resource(struct address_space *space);
const void *address_space_root(struct address_space *space);
uint16_t address_space_asid(struct address_space *space);
bool address_space_activate(struct address_space *space);
/* Give an address that is mapped but has no page yet the page it reads as.
 *
 * `AETHER_OK` is the answer when the access can go ahead, `AETHER_NO_MEMORY`
 * when the page could not be made because there was none to make it from, and
 * any other code is the refusal the access is. A fault handler tells the two
 * apart so that running out of memory is not reported as a bad address. */
int address_space_demand(struct address_space *space, uint64_t address,
                         bool missing, uint32_t needed, bool *parked);
/* Refresh every alias after sharing or replacing an object's physical pages.
 * count == 0 covers the whole object. No memory lock may be held. */
void address_space_memory_refresh(struct memory *memory, size_t index,
                                  size_t count);

int page_cursor_open(struct page_cursor *cursor, struct address_space *space,
                     uint64_t start, uint64_t length);
void page_cursor_close(struct page_cursor *cursor);
int page_cursor_query(struct page_cursor *cursor, uint64_t address,
                      struct page_mapping *mapping);
/* One page of an address space, as its mapping has it, with a reference taken
 * on the object it names. */
int address_space_lookup_page(struct address_space *space, uint64_t address,
                              struct page_mapping *mapping);
int address_space_map(struct address_space *space, uint64_t address,
                      struct memory *memory, size_t offset, size_t length,
                      uint32_t protections);
int address_space_map_any(struct address_space *space, uint64_t hint,
                          struct memory *memory, size_t offset, size_t length,
                          uint32_t protections, uint64_t *address);
int address_space_map_anonymous(struct address_space *space, uint64_t hint,
                                size_t length, uint32_t protections, bool fixed,
                                bool replace, uint64_t *address);
int address_space_replace(struct address_space *space, uint64_t address,
                          struct memory *memory, size_t offset, size_t length,
                          uint32_t protections);
int address_space_map_segments(struct address_space *space, uint64_t address,
                               const struct memory_segment *segments,
                               size_t count);
int address_space_map_segments_any(struct address_space *space, uint64_t hint,
                                   const struct memory_segment *segments,
                                   size_t count, uint64_t *address);
int address_space_unmap(struct address_space *space, uint64_t address,
                        size_t length);
int address_space_discard(struct address_space *space, uint64_t address,
                          size_t length);
int address_space_remap(struct address_space *space, uint64_t address,
                        struct memory *memory, size_t offset, size_t length,
                        uint32_t protections);
int address_space_protect(struct address_space *space, uint64_t address,
                          size_t length, uint32_t protections);
int address_space_read(struct address_space *space, void *destination,
                       uint64_t source, size_t length);
int address_space_write(struct address_space *space, uint64_t destination,
                        const void *source, size_t length);
int address_space_mincore(struct address_space *space, uint64_t address,
                          size_t pages, unsigned char *vector);

#endif
