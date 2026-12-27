#include <arch/aarch64.h>
#include <arch/mmu.h>
#include <arch/pagetable.h>
#include <kernel/cpu.h>
#include <kernel/spinlock.h>

/* Above this many pages, dropping the whole ASID is cheaper than each page. */
#define INVALIDATE_PAGES 16U

static struct spinlock asid_lock;
static uint64_t allocated_asids[1024];
static uint32_t asid_capacity;

void arch_address_space_init(void *root) { (void)root; }

void arch_user_memory_init(void) {
    allocated_asids[0] = 1;
    /* ID_AA64MMFR0_EL1.ASIDBits: 2 means 16 bits, otherwise 8. */
    unsigned int bits =
        ((read_sysreg(id_aa64mmfr0_el1) >> 4) & 15U) == 2 ? 16 : 8;
    asid_capacity = (UINT32_C(1) << bits) - 1;
}

void arch_user_memory_cpu_init(void) {}

uint16_t arch_asid_alloc(void) {
    uint64_t flags = spin_lock_irqsave(&asid_lock);
    for (size_t word = 0; word <= asid_capacity / 64; ++word) {
        if (allocated_asids[word] == UINT64_MAX)
            continue;
        unsigned int bit =
            (unsigned int)__builtin_ctzll(~allocated_asids[word]);
        if (word * 64 + bit > asid_capacity)
            break;
        allocated_asids[word] |= UINT64_C(1) << bit;
        spin_unlock_irqrestore(&asid_lock, flags);
        return (uint16_t)(word * 64 + bit);
    }
    spin_unlock_irqrestore(&asid_lock, flags);
    return 0;
}

uint32_t arch_asid_capacity(void) { return asid_capacity; }

void arch_user_invalidate_cpu(void) {
    __asm__ volatile("dsb ishst\ntlbi vmalle1\ndsb nsh\nisb" ::: "memory");
}

void arch_user_invalidate_local(uint16_t asid, uint64_t start,
                                uint64_t length) {
    if (length == 0)
        return;
    uint64_t tag = (uint64_t)asid << 48;
    __asm__ volatile("dsb ishst" ::: "memory");
    if (length > INVALIDATE_PAGES * PAGE_SIZE) {
        __asm__ volatile("tlbi aside1, %0" ::"r"(tag) : "memory");
    } else {
        uint64_t end = start + length;
        for (uint64_t address = ALIGN_DOWN(start, PAGE_SIZE); address < end;
             address += PAGE_SIZE)
            __asm__ volatile("tlbi vae1, %0" ::"r"(tag | (address >> 12))
                             : "memory");
    }
    __asm__ volatile("dsb nsh\nisb" ::: "memory");
}

/* The inner shareable forms reach every processor; no IPI is needed. */
void arch_user_invalidate(uint16_t asid, uint64_t start, uint64_t length) {
    if (length == 0)
        return;
    uint64_t tag = (uint64_t)asid << 48;
    __asm__ volatile("dsb ishst" ::: "memory");
    if (length > INVALIDATE_PAGES * PAGE_SIZE) {
        __asm__ volatile("tlbi aside1is, %0" ::"r"(tag) : "memory");
    } else {
        uint64_t end = start + length;
        for (uint64_t address = ALIGN_DOWN(start, PAGE_SIZE); address < end;
             address += PAGE_SIZE)
            __asm__ volatile("tlbi vae1is, %0" ::"r"(tag | (address >> 12))
                             : "memory");
    }
    __asm__ volatile("dsb ish\nisb" ::: "memory");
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
    uint64_t value = virt_to_phys(root) | ((uint64_t)asid << 48);
    if (read_sysreg(ttbr0_el1) == value)
        return;
    write_sysreg(ttbr0_el1, value);
    isb();
    /* ASID zero is shared by every space that could not get its own. */
    if (asid == 0)
        __asm__ volatile("tlbi aside1, xzr\ndsb nsh\nisb" ::: "memory");
}

void arch_user_sync_code(const void *page) {
    if (page == NULL) {
        __asm__ volatile("dsb ish\nic ialluis\ndsb ish\nisb" ::: "memory");
        return;
    }
    uint64_t type = read_sysreg(ctr_el0);
    uint64_t data_line = UINT64_C(4) << ((type >> 16) & 15);
    uint64_t code_line = UINT64_C(4) << (type & 15);
    uintptr_t start = (uintptr_t)page;
    for (uintptr_t line = start; line < start + PAGE_SIZE; line += data_line)
        __asm__ volatile("dc cvau, %0" ::"r"(line) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    for (uintptr_t line = start; line < start + PAGE_SIZE; line += code_line)
        __asm__ volatile("ic ivau, %0" ::"r"(line) : "memory");
    __asm__ volatile("dsb ish\nisb" ::: "memory");
}

void aarch64_cache_clean(const void *start, size_t length) {
    uint64_t line = UINT64_C(4) << ((read_sysreg(ctr_el0) >> 16) & 15);
    for (uintptr_t address = ALIGN_DOWN((uintptr_t)start, line);
         address < (uintptr_t)start + length; address += line)
        __asm__ volatile("dc cvac, %0" ::"r"(address) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

void aarch64_cache_clean_invalidate(const void *start, size_t length) {
    uint64_t line = UINT64_C(4) << ((read_sysreg(ctr_el0) >> 16) & 15);
    for (uintptr_t address = ALIGN_DOWN((uintptr_t)start, line);
         address < (uintptr_t)start + length; address += line)
        __asm__ volatile("dc civac, %0" ::"r"(address) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
