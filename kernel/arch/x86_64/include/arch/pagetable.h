#ifndef ARCH_PAGETABLE_H
#define ARCH_PAGETABLE_H

#include <arch/platform.h>
#include <aether/types.h>

#define ARCH_PT_LEVELS 4
#define ARCH_PT_MAX_LEVELS 4
#define ARCH_PT_ENTRIES 512

typedef uint64_t arch_pte_t;

static inline size_t arch_pt_index(uint64_t address, unsigned int level) {
    return (address >> (39 - level * 9)) & (ARCH_PT_ENTRIES - 1);
}

static inline uint64_t arch_pt_span(unsigned int level) {
    return UINT64_C(1) << (39 - level * 9);
}

static inline arch_pte_t arch_pt_table(const void *table) {
    return virt_to_phys(table) | UINT64_C(0x7);
}

static inline arch_pte_t arch_pt_page(const void *page, uint32_t protections) {
    uint64_t entry = virt_to_phys(page) | UINT64_C(0x7);
    if ((protections & AETHER_PROT_WRITE) == 0)
        entry &= ~UINT64_C(0x2);
    if ((protections & AETHER_PROT_EXECUTE) == 0)
        entry |= UINT64_C(1) << 63;
    return entry;
}

static inline uint32_t arch_pt_protections(arch_pte_t entry) {
    if ((entry & 1) == 0)
        return 0;
    uint32_t protections = AETHER_PROT_READ;
    if ((entry & 2) != 0)
        protections |= AETHER_PROT_WRITE;
    if ((entry & (UINT64_C(1) << 63)) == 0)
        protections |= AETHER_PROT_EXECUTE;
    return protections;
}

static inline uint64_t arch_pt_device_page(const void *page,
                                           uint32_t protections,
                                           bool write_combine) {
    /* PWT alone selects PAT entry 1, which is write-combining: see
     * arch_user_memory_cpu_init. PWT and PCD together are uncached. */
    return arch_pt_page(page, protections) | (UINT64_C(1) << 3) |
           (write_combine ? 0 : UINT64_C(1) << 4);
}

static inline void arch_pt_store(arch_pte_t *entry, arch_pte_t value) {
    __atomic_store_n(entry, value, __ATOMIC_RELEASE);
}

void arch_address_space_init(void *root);
void arch_user_memory_init(void);
void arch_user_memory_cpu_init(void);
uint16_t arch_asid_alloc(void);
uint32_t arch_asid_capacity(void);
void arch_asid_release(uint16_t asid);
void arch_user_invalidate(uint16_t asid, uint64_t start, uint64_t length);
void arch_user_invalidate_local(uint16_t asid, uint64_t start, uint64_t length);
void arch_user_invalidate_cpu(void);
void arch_user_switch(const void *root, uint16_t asid);
void arch_user_sync_code(const void *page);

#endif
