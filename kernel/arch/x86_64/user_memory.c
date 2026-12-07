#include <arch/mmu.h>
#include <arch/pagetable.h>
#include <kernel/address_space.h>
#include <kernel/cpu.h>
#include <kernel/spinlock.h>

#define PCID_COUNT 4096
#define IA32_PAT UINT32_C(0x277)
#define PAT_VALUE UINT64_C(0x0007040600070106)

static struct spinlock pcid_lock;
static uint64_t allocated_pcids[PCID_COUNT / 64];
static uint32_t pcid_hint;
static bool pcid_enabled;
static bool invpcid_supported;
static struct spinlock invalidate_lock;
static atomic_uint invalidate_pending;
static uint16_t invalidate_pcid;
static uint64_t invalidate_start;
static uint64_t invalidate_length;

struct invpcid_descriptor {
    uint64_t pcid;
    uint64_t address;
};

/* Accept IPIs while serializing shootdowns so two CPUs cannot wait forever. */
static uint64_t invalidate_acquire(void) {
    uint64_t flags = arch_irq_save();
    while (atomic_exchange_explicit(&invalidate_lock.held, true,
                                    memory_order_acquire)) {
        arch_irq_enable();
        while (
            atomic_load_explicit(&invalidate_lock.held, memory_order_relaxed))
            arch_relax();
        (void)arch_irq_save();
    }
    return flags;
}

static void invalidate_local(uint16_t pcid, uint64_t start, uint64_t length) {
    if (pcid_enabled) {
        if (length / PAGE_SIZE > 32) {
            const struct invpcid_descriptor descriptor = {pcid, 0};
            uint64_t type = 1;
            __asm__ volatile("invpcid %0, %1"
                             :
                             : "m"(descriptor), "r"(type)
                             : "memory");
            return;
        }
        for (uint64_t address = start; address < start + length;
             address += PAGE_SIZE) {
            const struct invpcid_descriptor descriptor = {pcid, address};
            uint64_t type = 0;
            __asm__ volatile("invpcid %0, %1"
                             :
                             : "m"(descriptor), "r"(type)
                             : "memory");
        }
        return;
    }
    if (length / PAGE_SIZE > 32) {
        /* The one case with too many pages to name one at a time. */
        if (!invpcid_supported) {
            uint64_t root;
            __asm__ volatile("movq %%cr3, %0" : "=r"(root));
            __asm__ volatile("movq %0, %%cr3" : : "r"(root) : "memory");
            return;
        }
        const struct invpcid_descriptor descriptor = {0, 0};
        uint64_t type = 3;
        __asm__ volatile("invpcid %0, %1"
                         :
                         : "m"(descriptor), "r"(type)
                         : "memory");
        return;
    }
    for (uint64_t address = start; address < start + length;
         address += PAGE_SIZE)
        __asm__ volatile("invlpg (%0)" : : "r"(address) : "memory");
}

void arch_user_memory_init(void) {
    uint32_t eax, ebx, ecx, edx;
    eax = 0;
    ecx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    uint32_t maximum = eax;
    eax = 1;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    bool pcid = (ecx & (1U << 17)) != 0;
    bool invpcid = false;
    if (maximum >= 7) {
        eax = 7;
        ecx = 0;
        __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
        invpcid = (ebx & (1U << 10)) != 0;
    }
    pcid_enabled = pcid && invpcid;
    invpcid_supported = invpcid;
    allocated_pcids[0] = 1;
}

void arch_user_memory_cpu_init(void) {
    /* The reset value with entry 1 turned from write-through, which no mapping
     * uses, into write-combining. Every CPU has to agree on it. */
    __asm__ volatile("wrmsr"
                     : /* no outputs */
                     : "c"(IA32_PAT), "a"((uint32_t)PAT_VALUE),
                       "d"((uint32_t)(PAT_VALUE >> 32)));
    if (!pcid_enabled)
        return;
    uint64_t control;
    __asm__ volatile("movq %%cr4, %0" : "=r"(control));
    control |= UINT64_C(1) << 17;
    __asm__ volatile("movq %0, %%cr4" : : "r"(control) : "memory");
}

uint16_t arch_asid_alloc(void) {
    uint64_t flags = spin_lock_irqsave(&pcid_lock);
    for (uint32_t visited = 0; visited < ARRAY_SIZE(allocated_pcids);
         ++visited) {
        uint32_t word = (pcid_hint + visited) % ARRAY_SIZE(allocated_pcids);
        uint64_t free = ~allocated_pcids[word];
        if (free == 0)
            continue;
        unsigned int bit = (unsigned int)__builtin_ctzll(free);
        allocated_pcids[word] |= UINT64_C(1) << bit;
        pcid_hint = word;
        spin_unlock_irqrestore(&pcid_lock, flags);
        return (uint16_t)(word * 64 + bit);
    }
    spin_unlock_irqrestore(&pcid_lock, flags);
    return 0;
}

uint32_t arch_asid_capacity(void) { return PCID_COUNT - 1; }

/* Can this processor be holding a translation of `asid` at all? */
static bool processor_in_space(const struct cpu *cpu, uint16_t asid) {
    struct address_space *space = cpu->address_space;
    return space != NULL && address_space_asid(space) == asid;
}

void arch_user_invalidate_local(uint16_t asid, uint64_t start,
                                uint64_t length) {
    uint64_t flags = arch_irq_save();
    arch_barrier();
    invalidate_local(asid, start, length);
    arch_irq_restore(flags);
}

void arch_user_invalidate(uint16_t asid, uint64_t start, uint64_t length) {
    if (length == 0)
        return;
    uint64_t flags = invalidate_acquire();
    /* The entries are already written by the caller; this is what makes them
     * visible to a processor before the check below can clear it to drop the
     * message, and to the one that is about to enter the space. */
    arch_barrier();
    bool narrow = !pcid_enabled;
    invalidate_pcid = asid;
    invalidate_start = start;
    invalidate_length = length;
    unsigned int targets = 0;
    struct cpu *current = arch_cpu_current();
    for (size_t index = 0; index < cpu_count(); ++index) {
        struct cpu *cpu = cpu_get(index);
        if (cpu != current &&
            atomic_load_explicit(&cpu->state, memory_order_acquire) ==
                CPU_ONLINE)
            ++targets;
    }
    atomic_store_explicit(&invalidate_pending, targets, memory_order_release);
    for (size_t index = 0; index < cpu_count(); ++index) {
        struct cpu *cpu = cpu_get(index);
        if (cpu == current ||
            atomic_load_explicit(&cpu->state, memory_order_acquire) !=
                CPU_ONLINE)
            continue;
        /* Every other processor settles the count exactly once, here or in the
         * acknowledgement of the message sent to it, so no pass over these has
         * to agree with another about who was counted. */
        if (narrow && !processor_in_space(cpu, asid)) {
            atomic_fetch_sub_explicit(&invalidate_pending, 1,
                                      memory_order_release);
            continue;
        }
        if (!arch_ipi_send(cpu->hardware_id, IPI_TLB))
            atomic_fetch_sub_explicit(&invalidate_pending, 1,
                                      memory_order_release);
    }
    invalidate_local(asid, start, length);
    while (atomic_load_explicit(&invalidate_pending, memory_order_acquire) !=
           0) {
        arch_irq_enable();
        arch_relax();
        (void)arch_irq_save();
    }
    spin_unlock_irqrestore(&invalidate_lock, flags);
}

void arch_user_invalidate_cpu(void) {
    if (atomic_load_explicit(&invalidate_pending, memory_order_acquire) == 0)
        return;
    invalidate_local(invalidate_pcid, invalidate_start, invalidate_length);
    atomic_fetch_sub_explicit(&invalidate_pending, 1, memory_order_release);
}

void arch_asid_release(uint16_t asid) {
    if (asid == 0 || asid >= PCID_COUNT)
        return;
    uint64_t flags = spin_lock_irqsave(&pcid_lock);
    allocated_pcids[asid / 64] &= ~(UINT64_C(1) << (asid % 64));
    pcid_hint = asid / 64;
    spin_unlock_irqrestore(&pcid_lock, flags);
}

void arch_user_switch(const void *root, uint16_t asid) {
    if (root == NULL)
        root = arch_empty_user_root();
    uint64_t value = virt_to_phys(root);
    if (pcid_enabled && asid != 0)
        value |= asid | (UINT64_C(1) << 63);
    __asm__ volatile("movq %0, %%cr3" : : "r"(value) : "memory");
}

void arch_user_sync_code(const void *page) { (void)page; }
