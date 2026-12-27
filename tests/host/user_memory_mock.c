#include <arch/pagetable.h>
#include <kernel/device.h>
#include <kernel/spinlock.h>

unsigned int riscv_pt_levels = 3;

static struct spinlock lock;
static bool identifiers[65536];
atomic_uint_fast64_t test_invalidations;
void (*test_invalidate_observer)(uint16_t, uint64_t, uint64_t);

void arch_user_memory_init(void) { identifiers[0] = true; }
void arch_user_memory_cpu_init(void) {}
void arch_address_space_init(void *root) { (void)root; }

/* A device window has no page table here -- the test's devices live in a plain
 * array the mock hands out -- but registering one still asks the architecture
 * whether the window could be mapped, and a mock that said no would be a mock
 * no device could be registered against. */
bool arch_mmu_map_device(uint64_t physical, uint64_t size) {
    return range_valid(physical, size, DEVICE_LIMIT);
}

/* Weak: tests that link kernel/resource/device.c get the real one. */
__attribute__((weak)) bool device_write_combine(const struct memory *memory) {
    (void)memory;
    return false;
}

uint16_t arch_asid_alloc(void) {
    uint64_t flags = spin_lock_irqsave(&lock);
    for (unsigned int index = 1; index < ARRAY_SIZE(identifiers); ++index) {
        if (!identifiers[index]) {
            identifiers[index] = true;
            spin_unlock_irqrestore(&lock, flags);
            return (uint16_t)index;
        }
    }
    spin_unlock_irqrestore(&lock, flags);
    return 0;
}

void arch_asid_release(uint16_t asid) {
    uint64_t flags = spin_lock_irqsave(&lock);
    identifiers[asid] = false;
    spin_unlock_irqrestore(&lock, flags);
}

atomic_uint_fast64_t test_local_invalidations;
void arch_user_invalidate_local(uint16_t asid, uint64_t start,
                                uint64_t length) {
    (void)asid;
    (void)start;
    (void)length;
    atomic_fetch_add_explicit(&test_local_invalidations, 1,
                              memory_order_relaxed);
}

void arch_user_invalidate(uint16_t asid, uint64_t start, uint64_t length) {
    (void)asid;
    (void)start;
    (void)length;
    atomic_fetch_add_explicit(&test_invalidations, 1, memory_order_seq_cst);
    if (test_invalidate_observer != NULL)
        test_invalidate_observer(asid, start, length);
}

void arch_user_sync_code(const void *page) { (void)page; }
