#include <arch/pagetable.h>
#include <arch/mmu.h>
#include <arch/sbi.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/spinlock.h>

static struct spinlock asid_lock;
static uint64_t allocated_asids[1024];

void arch_address_space_init(void *root) {
    const arch_pte_t *kernel = arch_empty_user_root();
    memcpy((arch_pte_t *)root + 256, kernel + 256, 256 * sizeof(arch_pte_t));
}
void arch_user_memory_init(void) { allocated_asids[0] = 1; }
void arch_user_memory_cpu_init(void) {
#define SSTATUS_SUM (UINT64_C(1) << 18)
    __asm__ volatile("csrc sstatus, %0" ::"r"(SSTATUS_SUM) : "memory");
}
uint16_t arch_asid_alloc(void) {
    uint64_t flags = spin_lock_irqsave(&asid_lock);
    for (size_t word = 0; word < ARRAY_SIZE(allocated_asids); ++word) {
        if (allocated_asids[word] == UINT64_MAX)
            continue;
        unsigned int bit =
            (unsigned int)__builtin_ctzll(~allocated_asids[word]);
        allocated_asids[word] |= UINT64_C(1) << bit;
        spin_unlock_irqrestore(&asid_lock, flags);
        return (uint16_t)(word * 64 + bit);
    }
    spin_unlock_irqrestore(&asid_lock, flags);
    return 0;
}
uint32_t arch_asid_capacity(void) { return 65535; }
void arch_user_invalidate_cpu(void) {
    __asm__ volatile("sfence.vma" ::: "memory");
}
void arch_user_invalidate(uint16_t asid, uint64_t start, uint64_t length) {
    (void)asid;
    (void)start;
    if (length == 0)
        return;
    arch_barrier();
    arch_user_invalidate_cpu();
    for (size_t index = 0; index < cpu_count(); ++index) {
        struct cpu *cpu = cpu_get(index);
        if (cpu == arch_cpu_current() ||
            atomic_load_explicit(&cpu->state, memory_order_acquire) !=
                CPU_ONLINE)
            continue;
        uint64_t hart = cpu->hardware_id;
        if (sbi_call(SBI_RFENCE, 1, UINT64_C(1) << (hart % 64),
                     hart - hart % 64, 0, UINT64_MAX)
                .error != 0)
            kernel_fatal("SBI remote TLB invalidation failed");
    }
}
void arch_asid_release(uint16_t asid) {
    if (asid == 0)
        return;
    arch_user_invalidate(asid, 0, USER_LIMIT);
    uint64_t flags = spin_lock_irqsave(&asid_lock);
    allocated_asids[asid / 64] &= ~(UINT64_C(1) << (asid % 64));
    spin_unlock_irqrestore(&asid_lock, flags);
}
void arch_user_switch(const void *root, uint16_t asid) {
    (void)asid;
    if (root == NULL)
        root = arch_empty_user_root();
    uint64_t satp = riscv_satp_mode | (virt_to_phys(root) >> 12);
    __asm__ volatile("csrw satp, %0\nsfence.vma\nfence.i" ::"r"(satp)
                     : "memory");
}
void arch_user_sync_code(const void *page) {
    (void)page;
    arch_barrier();
    __asm__ volatile("fence.i" ::: "memory");
    for (size_t index = 0; index < cpu_count(); ++index) {
        struct cpu *cpu = cpu_get(index);
        if (cpu == arch_cpu_current() ||
            atomic_load_explicit(&cpu->state, memory_order_acquire) !=
                CPU_ONLINE)
            continue;
        uint64_t hart = cpu->hardware_id;
        if (sbi_call(SBI_RFENCE, 0, UINT64_C(1) << (hart % 64),
                     hart - hart % 64, 0, 0)
                .error != 0)
            kernel_fatal("SBI remote instruction fence failed");
    }
}
