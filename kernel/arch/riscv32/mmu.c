#include <arch/mmu.h>
#include <arch/pagetable.h>
#include <kernel/cpu.h>
#include <kernel/page.h>

static arch_pte_t *kernel_root;

#define KERNEL_RW                                                              \
    (RISCV_PTE_VALID | RISCV_PTE_READ | RISCV_PTE_WRITE | RISCV_PTE_ACCESSED | \
     RISCV_PTE_DIRTY)

static arch_pte_t *mapping_entry(uint64_t physical, unsigned int target) {
    arch_pte_t *table = kernel_root;
    uint64_t address = physical + KERNEL_DIRECT_BASE;
    for (unsigned int level = 0; level <= target; ++level) {
        arch_pte_t *entry = &table[arch_pt_index(address, level)];
        if (level == target)
            return entry;

        if ((*entry & RISCV_PTE_VALID) == 0 || (*entry & 14) != 0) {
            arch_pte_t *child = page_alloc(0);
            if (child == NULL)
                return NULL;

            if ((*entry & RISCV_PTE_VALID) != 0) {
                uint64_t base = riscv_pte_address(*entry);
                arch_pte_t flags = *entry & ~RISCV_PTE_PPN;
                for (size_t slot = 0; slot < ARCH_PT_ENTRIES; ++slot)
                    child[slot] =
                        (arch_pte_t)(((base + slot * arch_pt_span(level + 1)) >>
                                      2) |
                                     flags);
            }
            *entry = arch_pt_table(child);
        }
        table = phys_to_virt(riscv_pte_address(*entry));
    }
    return NULL;
}

static bool map_region(uint64_t physical, uint64_t size) {
    if (!range_valid(physical, size, PHYSICAL_LIMIT))
        return false;
    uint64_t end = ALIGN_UP(physical + size, PAGE_SIZE);
    physical = ALIGN_DOWN(physical, PAGE_SIZE);
    uint64_t leaf_span = arch_pt_span(ARCH_PT_LEVELS - 2);

    while (physical < end) {
        unsigned int level = ARCH_PT_LEVELS - 1;
        if ((physical & (leaf_span - 1)) == 0 && end - physical >= leaf_span)
            --level;

        arch_pte_t *entry = mapping_entry(physical, level);
        if (entry == NULL)
            return false;
        if ((*entry & RISCV_PTE_VALID) != 0 && (*entry & 14) == 0) {
            ++level;
            entry = mapping_entry(physical, level);
            if (entry == NULL)
                return false;
        }

        *entry = (arch_pte_t)((physical >> 2) | KERNEL_RW);
        physical += arch_pt_span(level);
    }
    return true;
}

bool arch_mmu_map_device(uint64_t physical, uint64_t size) {
    return map_region(physical, size);
}

static bool protect_region(const void *start, const void *end, uint32_t flags) {
    for (uint64_t physical = virt_to_phys(start); physical < virt_to_phys(end);
         physical += PAGE_SIZE) {
        arch_pte_t *entry = mapping_entry(physical, ARCH_PT_LEVELS - 1);
        if (entry == NULL)
            return false;
        *entry = flags != 0 ? (arch_pte_t)((physical >> 2) | flags) : 0;
    }
    return true;
}

bool arch_kernel_memory_init(const struct boot_info *info) {
    kernel_root = page_alloc(0);
    if (kernel_root == NULL)
        return false;

    for (size_t index = 0; index < info->memory_count; ++index)
        if (!map_region(info->memory[index].base, info->memory[index].size))
            return false;
    for (size_t index = 0; index < info->device_count; ++index)
        for (size_t region = 0; region < info->devices[index].resource_count;
             ++region) {
            const struct boot_resource *resource =
                &info->devices[index].resources[region];
            if (resource->type == BOOT_RESOURCE_MMIO &&
                !map_region(resource->base, resource->size))
                return false;
        }

    extern char _text_start[], _text_end[], _rodata_start[], _rodata_end[],
        _boot_stack_guard[];
    if (!protect_region(_text_start, _text_end,
                        (KERNEL_RW & ~RISCV_PTE_WRITE) | RISCV_PTE_EXECUTE) ||
        !protect_region(_rodata_start, _rodata_end,
                        KERNEL_RW & ~RISCV_PTE_WRITE) ||
        !protect_region(_boot_stack_guard, _boot_stack_guard + PAGE_SIZE, 0))
        return false;

    for (size_t index = 0; index < cpu_count(); ++index) {
        struct cpu *cpu = cpu_get(index);
        if (cpu->stack_allocation == NULL)
            continue;
        if (!protect_region(cpu->stack_allocation,
                            (char *)cpu->stack_allocation + PAGE_SIZE, 0))
            return false;
        cpu->stack_top -= 16;
    }

    arch_user_memory_init();
    arch_kernel_memory_activate();
    return true;
}

void arch_kernel_memory_activate(void) {
    arch_user_memory_cpu_init();
    arch_user_switch(NULL, 0);
}

const void *arch_empty_user_root(void) { return kernel_root; }

bool arch_exception_fixup(struct arch_frame *frame) {
    /* A fixup pair is two addresses of the target's own width. */
    struct fixup {
        uint32_t fault_pc;
        uint32_t recover_pc;
    };
    extern const struct fixup _exception_fixup_start[], _exception_fixup_end[];
    for (const struct fixup *entry = _exception_fixup_start;
         entry < _exception_fixup_end; ++entry)
        if (entry->fault_pc == frame->pc) {
            frame->pc = entry->recover_pc;
            return true;
        }
    return false;
}
