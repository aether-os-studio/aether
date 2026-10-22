#include <arch/pagetable.h>
#include <arch/mmu.h>
#include <arch/sbi.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/spinlock.h>

static struct spinlock asid_lock;
static uint64_t allocated_asids[1024];
static atomic_uint asid_mask = UINT16_MAX;

static void probe_asids(void) {
    uint64_t original, probed;
    __asm__ volatile("csrr %0, satp" : "=r"(original));
    uint64_t candidate = original | (UINT64_C(0xffff) << 44);
    __asm__ volatile("csrw satp, %1\ncsrr %0, satp\ncsrw satp, %2\nsfence.vma"
                     : "=&r"(probed)
                     : "r"(candidate), "r"(original)
                     : "memory");
    unsigned int supported = (unsigned int)((probed >> 44) & UINT16_MAX);
    unsigned int previous =
        atomic_load_explicit(&asid_mask, memory_order_relaxed);
    /* All harts probe before userspace starts. Use the common ASID width. */
    while (supported < previous &&
           !atomic_compare_exchange_weak_explicit(
               &asid_mask, &previous, supported, memory_order_relaxed,
               memory_order_relaxed)) {
    }
}

void arch_address_space_init(void *root) {
    const arch_pte_t *kernel = arch_empty_user_root();
    memcpy((arch_pte_t *)root + 256, kernel + 256, 256 * sizeof(arch_pte_t));
}
void arch_user_memory_init(void) {
    allocated_asids[0] = 1;
    probe_asids();
}
void arch_user_memory_cpu_init(void) {
#define SSTATUS_SUM (UINT64_C(1) << 18)
    __asm__ volatile("csrc sstatus, %0" ::"r"(SSTATUS_SUM) : "memory");
    probe_asids();
}
uint16_t arch_asid_alloc(void) {
    uint64_t flags = spin_lock_irqsave(&asid_lock);
    uint32_t capacity = arch_asid_capacity();
    for (size_t word = 0; word <= capacity / 64; ++word) {
        if (allocated_asids[word] == UINT64_MAX)
            continue;
        unsigned int bit =
            (unsigned int)__builtin_ctzll(~allocated_asids[word]);
        if (word * 64 + bit > capacity)
            break;
        allocated_asids[word] |= UINT64_C(1) << bit;
        spin_unlock_irqrestore(&asid_lock, flags);
        return (uint16_t)(word * 64 + bit);
    }
    spin_unlock_irqrestore(&asid_lock, flags);
    return 0;
}
uint32_t arch_asid_capacity(void) {
    unsigned int mask = atomic_load_explicit(&asid_mask, memory_order_relaxed);
    /* Retain software identifiers when hardware has no ASID field. */
    return mask != 0 ? mask : UINT16_MAX;
}
void arch_user_invalidate_cpu(void) {
    __asm__ volatile("sfence.vma" ::: "memory");
}
void arch_user_invalidate_local(uint16_t asid, uint64_t start,
                                uint64_t length) {
    if (length == 0)
        return;
    arch_barrier();
    bool tagged = asid != 0 &&
                  atomic_load_explicit(&asid_mask, memory_order_relaxed) != 0;
    if (!tagged)
        arch_user_invalidate_cpu();
    else if (length > 16 * PAGE_SIZE)
        __asm__ volatile("sfence.vma zero, %0" ::"r"((uint64_t)asid)
                         : "memory");
    else {
        uint64_t end = start + length;
        for (uint64_t address = ALIGN_DOWN(start, PAGE_SIZE); address < end;
             address += PAGE_SIZE)
            __asm__ volatile("sfence.vma %0, %1" ::"r"(address),
                             "r"((uint64_t)asid)
                             : "memory");
    }
}

void arch_user_invalidate(uint16_t asid, uint64_t start, uint64_t length) {
    if (length == 0)
        return;
    arch_user_invalidate_local(asid, start, length);
    bool tagged = asid != 0 &&
                  atomic_load_explicit(&asid_mask, memory_order_relaxed) != 0;
    for (size_t index = 0; index < cpu_count(); ++index) {
        struct cpu *cpu = cpu_get(index);
        if (cpu == arch_cpu_current() ||
            atomic_load_explicit(&cpu->state, memory_order_acquire) !=
                CPU_ONLINE)
            continue;
        uint64_t hart = cpu->hardware_id;
        if (sbi_call5(SBI_RFENCE, tagged ? 2 : 1, UINT64_C(1) << (hart % 64),
                      hart - hart % 64, start, length, asid)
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
    if (root == NULL)
        root = arch_empty_user_root();
    asid &= (uint16_t)atomic_load_explicit(&asid_mask, memory_order_relaxed);
    uint64_t satp =
        riscv_satp_mode | (virt_to_phys(root) >> 12) | ((uint64_t)asid << 44);
    uint64_t current;
    __asm__ volatile("csrr %0, satp" : "=r"(current));
    if (current == satp)
        return;
    __asm__ volatile("csrw satp, %0" ::"r"(satp) : "memory");
    if (asid == 0)
        arch_user_invalidate_cpu();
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
