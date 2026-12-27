#ifndef ARCH_PAGETABLE_H
#define ARCH_PAGETABLE_H
#include <arch/platform.h>
#include <aether/types.h>
#define ARCH_PT_MAX_LEVELS 5
#define ARCH_PT_LEVELS riscv_pt_levels
#define ARCH_PT_ENTRIES 512
#define RISCV_PTE_VALID UINT64_C(1)
#define RISCV_PTE_READ UINT64_C(2)
#define RISCV_PTE_WRITE UINT64_C(4)
#define RISCV_PTE_EXECUTE UINT64_C(8)
#define RISCV_PTE_USER UINT64_C(16)
#define RISCV_PTE_ACCESSED UINT64_C(64)
#define RISCV_PTE_DIRTY UINT64_C(128)
#define RISCV_PTE_PPN UINT64_C(0x003ffffffffffc00)
typedef uint64_t arch_pte_t;
static inline unsigned int riscv_pt_shift(unsigned int level) {
    return 12 + 9 * (ARCH_PT_LEVELS - 1 - level);
}
static inline size_t arch_pt_index(uint64_t address, unsigned int level) {
    return (address >> riscv_pt_shift(level)) & 511;
}
static inline uint64_t arch_pt_span(unsigned int level) {
    return UINT64_C(1) << riscv_pt_shift(level);
}
static inline uint64_t riscv_pte_address(arch_pte_t entry) {
    return (entry & RISCV_PTE_PPN) << 2;
}
static inline arch_pte_t arch_pt_table(const void *table) {
    return (virt_to_phys(table) >> 2) | RISCV_PTE_VALID;
}
static inline arch_pte_t arch_pt_page(const void *page, uint32_t protections) {
    uint64_t entry = (virt_to_phys(page) >> 2) | RISCV_PTE_VALID |
                     RISCV_PTE_USER | RISCV_PTE_ACCESSED | RISCV_PTE_DIRTY;
    if ((protections & (AETHER_PROT_READ | AETHER_PROT_WRITE)) != 0)
        entry |= RISCV_PTE_READ;
    if ((protections & AETHER_PROT_WRITE) != 0)
        entry |= RISCV_PTE_WRITE;
    if ((protections & AETHER_PROT_EXECUTE) != 0)
        entry |= RISCV_PTE_EXECUTE;
    return entry;
}
static inline uint32_t arch_pt_protections(arch_pte_t entry) {
    if ((entry & RISCV_PTE_VALID) == 0)
        return 0;
    return ((entry & RISCV_PTE_READ) != 0 ? AETHER_PROT_READ : 0U) |
           ((entry & RISCV_PTE_WRITE) != 0 ? AETHER_PROT_WRITE : 0U) |
           ((entry & RISCV_PTE_EXECUTE) != 0 ? AETHER_PROT_EXECUTE : 0U);
}
static inline arch_pte_t arch_pt_device_page(const void *page,
                                             uint32_t protections,
                                             bool write_combine) {
    (void)write_combine;
    return arch_pt_page(page, protections);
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
