#include <arch/pagetable.h>
#include <arch/mmu.h>
#include <arch/sbi.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/spinlock.h>

/* Sv32 gives satp a 9-bit ASID, so 512 identities are the whole field. */
#define RISCV_ASID_BITS 9
#define RISCV_ASID_MASK ((UINT32_C(1) << RISCV_ASID_BITS) - 1)
#define RISCV_SATP_MODE UINT32_C(0x80000000)

static struct spinlock asid_lock;
static uint64_t allocated_asids[8];
static atomic_uint asid_mask = RISCV_ASID_MASK;

static void probe_asids(void) {
    uint32_t original, probed;
    __asm__ volatile("csrr %0, satp" : "=r"(original));
    uint32_t candidate = original | (RISCV_ASID_MASK << 22);
    __asm__ volatile("csrw satp, %1\ncsrr %0, satp\ncsrw satp, %2\nsfence.vma"
                     : "=&r"(probed)
                     : "r"(candidate), "r"(original)
                     : "memory");

    unsigned int supported = (probed >> 22) & RISCV_ASID_MASK;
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
    /* Everything above user space is the kernel's own half of the root, so the
     * new table starts with a copy of those entries. */
    size_t first = (size_t)(USER_LIMIT >> riscv_pt_shift(0));
    memcpy((arch_pte_t *)root + first, kernel + first,
           (ARCH_PT_ENTRIES - first) * sizeof(arch_pte_t));
}

void arch_user_memory_init(void) {
    allocated_asids[0] = 1;
    probe_asids();
}

void arch_user_memory_cpu_init(void) {
#define SSTATUS_SUM (UINT32_C(1) << 18)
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
    return mask != 0 ? mask : RISCV_ASID_MASK;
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
        __asm__ volatile("sfence.vma zero, %0" ::"r"((uint32_t)asid)
                         : "memory");
    else {
        uint64_t end = start + length;
        for (uint64_t address = ALIGN_DOWN(start, PAGE_SIZE); address < end;
             address += PAGE_SIZE)
            __asm__ volatile("sfence.vma %0, %1" ::"r"((uint32_t)address),
                             "r"((uint32_t)asid)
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
        uint32_t hart = (uint32_t)cpu->hardware_id;
        if (sbi_call5(SBI_RFENCE, tagged ? 2 : 1, 1U << (hart % 32),
                      hart - hart % 32, (uint32_t)start, (uint32_t)length,
                      tagged ? (uint32_t)asid : 0)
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
    uint32_t satp = RISCV_SATP_MODE | (uint32_t)(virt_to_phys(root) >> 12) |
                    ((uint32_t)asid << 22);
    uint32_t current;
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
        uint32_t hart = (uint32_t)cpu->hardware_id;
        if (sbi_call(SBI_RFENCE, 0, 1U << (hart % 32), hart - hart % 32, 0, 0)
                .error != 0)
            kernel_fatal("SBI remote instruction fence failed");
    }
}
