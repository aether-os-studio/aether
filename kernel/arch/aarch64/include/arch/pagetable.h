#ifndef ARCH_PAGETABLE_H
#define ARCH_PAGETABLE_H
#include <arch/platform.h>
#include <aether/types.h>

/* The 4 KiB granule with 48-bit addresses: four levels of 512 entries. */
#define ARCH_PT_MAX_LEVELS 4
#define ARCH_PT_LEVELS 4
#define ARCH_PT_ENTRIES 512

#define AARCH64_PTE_VALID UINT64_C(1)
/* At the last level, and above it for a table rather than a block. */
#define AARCH64_PTE_TABLE UINT64_C(2)
#define AARCH64_PTE_PAGE UINT64_C(2)
#define AARCH64_PTE_ATTR(index) ((uint64_t)(index) << 2)
#define AARCH64_PTE_USER (UINT64_C(1) << 6)
#define AARCH64_PTE_READ_ONLY (UINT64_C(1) << 7)
#define AARCH64_PTE_INNER_SHARE (UINT64_C(3) << 8)
#define AARCH64_PTE_ACCESSED (UINT64_C(1) << 10)
#define AARCH64_PTE_NOT_GLOBAL (UINT64_C(1) << 11)
#define AARCH64_PTE_PXN (UINT64_C(1) << 53)
#define AARCH64_PTE_UXN (UINT64_C(1) << 54)
#define AARCH64_PTE_ADDRESS UINT64_C(0x0000fffffffff000)

/* The memory types MAIR_EL1 is loaded with, by index. */
#define AARCH64_MAIR_NORMAL 0U
#define AARCH64_MAIR_DEVICE 1U
#define AARCH64_MAIR_NORMAL_NC 2U
#define AARCH64_MAIR_DEVICE_STRICT 3U
#define AARCH64_MAIR_VALUE UINT64_C(0x00000000004404ff)

typedef uint64_t arch_pte_t;

static inline unsigned int aarch64_pt_shift(unsigned int level) {
    return 39 - 9 * level;
}
static inline size_t arch_pt_index(uint64_t address, unsigned int level) {
    return (address >> aarch64_pt_shift(level)) & 511;
}
static inline uint64_t arch_pt_span(unsigned int level) {
    return UINT64_C(1) << aarch64_pt_shift(level);
}
static inline uint64_t aarch64_pte_address(arch_pte_t entry) {
    return entry & AARCH64_PTE_ADDRESS;
}
static inline arch_pte_t arch_pt_table(const void *table) {
    return virt_to_phys(table) | AARCH64_PTE_TABLE | AARCH64_PTE_VALID;
}
static inline arch_pte_t aarch64_user_page(uint64_t physical,
                                           uint32_t protections,
                                           unsigned int attribute) {
    uint64_t entry = physical | AARCH64_PTE_PAGE | AARCH64_PTE_VALID |
                     AARCH64_PTE_ATTR(attribute) | AARCH64_PTE_USER |
                     AARCH64_PTE_ACCESSED | AARCH64_PTE_NOT_GLOBAL |
                     AARCH64_PTE_PXN;
    /* Device memory is outer shareable by definition; the field is ignored. */
    if (attribute == AARCH64_MAIR_NORMAL)
        entry |= AARCH64_PTE_INNER_SHARE;
    if ((protections & AETHER_PROT_WRITE) == 0)
        entry |= AARCH64_PTE_READ_ONLY;
    if ((protections & AETHER_PROT_EXECUTE) == 0)
        entry |= AARCH64_PTE_UXN;
    return entry;
}
static inline arch_pte_t arch_pt_page(const void *page, uint32_t protections) {
    return aarch64_user_page(virt_to_phys(page), protections,
                             AARCH64_MAIR_NORMAL);
}
static inline uint32_t arch_pt_protections(arch_pte_t entry) {
    if ((entry & AARCH64_PTE_VALID) == 0)
        return 0;
    return AETHER_PROT_READ |
           ((entry & AARCH64_PTE_READ_ONLY) == 0 ? AETHER_PROT_WRITE : 0U) |
           ((entry & AARCH64_PTE_UXN) == 0 ? AETHER_PROT_EXECUTE : 0U);
}
/* Registers are device memory; pixels are uncached normal memory, since device
   memory faults on the unaligned and DC ZVA stores copy routines make. */
static inline arch_pte_t arch_pt_device_page(const void *page,
                                             uint32_t protections,
                                             bool write_combine) {
    return aarch64_user_page(
        virt_to_phys(page), protections & ~(uint32_t)AETHER_PROT_EXECUTE,
        write_combine ? AARCH64_MAIR_NORMAL_NC : AARCH64_MAIR_DEVICE);
}
static inline void arch_pt_store(arch_pte_t *entry, arch_pte_t value) {
    __atomic_store_n(entry, value, __ATOMIC_RELEASE);
    /* The walker does not snoop the store buffer. */
    __asm__ volatile("dsb ishst" ::: "memory");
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
