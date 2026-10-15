#include <arch/mmu.h>
#include <arch/pagetable.h>
#include <kernel/cpu.h>
#include <kernel/page.h>

#define PTE_PRESENT UINT64_C(1)
#define PTE_WRITE UINT64_C(2)
#define PTE_LARGE (UINT64_C(1) << 7)
#define PTE_GLOBAL (UINT64_C(1) << 8)
#define PTE_NX (UINT64_C(1) << 63)
#define PTE_ADDRESS UINT64_C(0x000ffffffffff000)
#define PTE_NORMAL (PTE_PRESENT | PTE_WRITE | PTE_GLOBAL | PTE_NX)
#define PTE_DEVICE (PTE_NORMAL | (UINT64_C(1) << 3) | (UINT64_C(1) << 4))
#define LARGE_PAGE_SIZE (UINT64_C(1) << 21)

static arch_pte_t *kernel_root;
static arch_pte_t *empty_root;

static arch_pte_t *mapping_entry(uint64_t address, unsigned int target_level,
                                 bool create) {
    arch_pte_t *table = kernel_root;
    for (unsigned int level = 0; level <= target_level; ++level) {
        size_t index = arch_pt_index(address, level);
        arch_pte_t *entry = &table[index];
        if (level == target_level)
            return entry;
        if ((*entry & PTE_PRESENT) == 0) {
            if (!create)
                return NULL;
            arch_pte_t *child = page_alloc(0);
            if (child == NULL)
                return NULL;
            *entry = virt_to_phys(child) | PTE_PRESENT | PTE_WRITE;
        } else if ((*entry & PTE_LARGE) != 0) {
            if (!create)
                return NULL;
            arch_pte_t old = *entry;
            arch_pte_t *child = page_alloc(0);
            if (child == NULL)
                return NULL;
            uint64_t base = old & PTE_ADDRESS;
            uint64_t flags = old & ~PTE_ADDRESS & ~PTE_LARGE;
            uint64_t span = arch_pt_span(level + 1);
            for (size_t slot = 0; slot < ARCH_PT_ENTRIES; ++slot)
                child[slot] = base + slot * span + flags |
                              (level + 1 != ARCH_PT_LEVELS - 1 ? PTE_LARGE : 0);
            *entry = virt_to_phys(child) | PTE_PRESENT | PTE_WRITE;
        }
        table = phys_to_virt(*entry & PTE_ADDRESS);
    }
    return NULL;
}

static bool map_region_within(struct boot_region region, uint64_t flags,
                              uint64_t limit) {
    if (!range_valid(region.base, region.size, limit))
        return false;
    uint64_t end = ALIGN_UP(region.base + region.size, PAGE_SIZE);
    for (uint64_t physical = ALIGN_DOWN(region.base, PAGE_SIZE);
         physical < end;) {
        bool large = physical % LARGE_PAGE_SIZE == 0 &&
                     end - physical >= LARGE_PAGE_SIZE;
        unsigned int level = large ? 2 : 3;
        uint64_t virtual_address = KERNEL_DIRECT_BASE + physical;
        arch_pte_t *entry = mapping_entry(virtual_address, level, true);
        if (entry == NULL)
            return false;
        *entry = physical | flags | (large ? PTE_LARGE : 0);
        physical += large ? LARGE_PAGE_SIZE : PAGE_SIZE;
    }
    return true;
}

static bool map_region(struct boot_region region, uint64_t flags) {
    return map_region_within(region, flags, PHYSICAL_LIMIT);
}

bool arch_mmu_map_device(uint64_t physical, uint64_t size) {
    return map_region_within((struct boot_region){physical, size}, PTE_DEVICE,
                             DEVICE_LIMIT);
}

static bool map_identity(struct boot_region region, uint64_t flags) {
    if (!range_valid(region.base, region.size, PHYSICAL_LIMIT))
        return false;
    uint64_t end = ALIGN_UP(region.base + region.size, PAGE_SIZE);
    for (uint64_t physical = ALIGN_DOWN(region.base, PAGE_SIZE); physical < end;
         physical += PAGE_SIZE) {
        arch_pte_t *entry = mapping_entry(physical, 3, true);
        if (entry == NULL)
            return false;
        *entry = physical | flags;
    }
    return true;
}

static bool protect_region(const void *start, const void *end, uint64_t flags) {
    for (uint64_t address = (uintptr_t)start; address < (uintptr_t)end;
         address += PAGE_SIZE) {
        arch_pte_t *entry = mapping_entry(address, 3, true);
        if (entry == NULL || (*entry & PTE_PRESENT) == 0)
            return false;
        *entry = virt_to_phys((const void *)(uintptr_t)address) | flags;
    }
    return true;
}

static bool guard_page(const void *address) {
    arch_pte_t *entry = mapping_entry((uintptr_t)address, 3, true);
    if (entry == NULL)
        return false;
    *entry = 0;
    return true;
}

bool arch_kernel_memory_init(const struct boot_info *info) {
    kernel_root = page_alloc(0);
    empty_root = page_alloc(0);
    if (kernel_root == NULL || empty_root == NULL)
        return false;
    if (!map_identity((struct boot_region){0x8000, PAGE_SIZE},
                      PTE_NORMAL & ~PTE_WRITE & ~PTE_NX))
        return false;
    for (size_t index = 0; index < info->memory_count; ++index) {
        if (!map_region(info->memory[index], PTE_NORMAL))
            return false;
    }
    for (size_t index = 0; index < info->device_count; ++index) {
        const struct boot_device *device = &info->devices[index];
        for (size_t resource = 0; resource < device->resource_count;
             ++resource) {
            if (device->resources[resource].type == BOOT_RESOURCE_MMIO &&
                !map_region(
                    (struct boot_region){device->resources[resource].base,
                                         device->resources[resource].size},
                    PTE_DEVICE))
                return false;
        }
    }
    extern char _text_start[], _text_end[], _rodata_start[], _rodata_end[],
        _boot_stack_guard[];
    if (!protect_region(_text_start, _text_end,
                        (PTE_NORMAL & ~PTE_WRITE & ~PTE_NX)) ||
        !protect_region(_rodata_start, _rodata_end, PTE_NORMAL & ~PTE_WRITE) ||
        !guard_page(_boot_stack_guard))
        return false;
    for (size_t index = 0; index < cpu_count(); ++index) {
        const struct cpu *cpu = cpu_get(index);
        if (cpu->stack_allocation != NULL && !guard_page(cpu->stack_allocation))
            return false;
    }
    arch_user_memory_init();
    arch_address_space_init(empty_root);
    arch_kernel_memory_activate();
    return true;
}

void arch_kernel_memory_activate(void) {
    arch_user_memory_cpu_init();
    uint64_t root = virt_to_phys(kernel_root);
    __asm__ volatile("movq %0, %%cr3" : : "r"(root) : "memory");
    uint64_t control;
    __asm__ volatile("movq %%cr0, %0" : "=r"(control));
    control |= UINT64_C(1) << 16;
    __asm__ volatile("movq %0, %%cr0" : : "r"(control) : "memory");
}

const void *arch_empty_user_root(void) { return empty_root; }

uint64_t arch_kernel_root_physical(void) { return virt_to_phys(kernel_root); }

bool arch_exception_fixup(struct arch_frame *frame) {
    struct fixup {
        uint64_t fault_pc;
        uint64_t recover_pc;
    };
    extern const struct fixup _exception_fixup_start[], _exception_fixup_end[];
    for (const struct fixup *entry = _exception_fixup_start;
         entry < _exception_fixup_end; ++entry) {
        if (entry->fault_pc == frame->pc) {
            frame->pc = entry->recover_pc;
            return true;
        }
    }
    return false;
}

void arch_address_space_init(void *root) {
    arch_pte_t *entries = root;
    for (size_t index = ARCH_PT_ENTRIES / 2; index < ARCH_PT_ENTRIES; ++index)
        entries[index] = kernel_root[index];
}
