#include <arch/aarch64.h>
#include <arch/mmu.h>
#include <arch/pagetable.h>
#include <kernel/cpu.h>
#include <kernel/page.h>

#define DESCRIPTOR_TYPE UINT64_C(3)
#define DESCRIPTOR_BLOCK UINT64_C(1)
#define KERNEL_COMMON                                                          \
    (AARCH64_PTE_VALID | AARCH64_PTE_ACCESSED | AARCH64_PTE_UXN)
#define KERNEL_DATA                                                            \
    (KERNEL_COMMON | AARCH64_PTE_ATTR(AARCH64_MAIR_NORMAL) |                   \
     AARCH64_PTE_INNER_SHARE | AARCH64_PTE_PXN)
#define KERNEL_DEVICE                                                          \
    (KERNEL_COMMON | AARCH64_PTE_ATTR(AARCH64_MAIR_DEVICE) | AARCH64_PTE_PXN)
#define KERNEL_TEXT                                                            \
    (KERNEL_COMMON | AARCH64_PTE_ATTR(AARCH64_MAIR_NORMAL) |                   \
     AARCH64_PTE_INNER_SHARE | AARCH64_PTE_READ_ONLY)
#define KERNEL_RODATA (KERNEL_DATA | AARCH64_PTE_READ_ONLY)
#define ATTRIBUTES (~AARCH64_PTE_ADDRESS & ~DESCRIPTOR_TYPE)

static arch_pte_t *kernel_root;

static bool is_table(arch_pte_t entry, unsigned int level) {
    return level < ARCH_PT_LEVELS - 1 &&
           (entry & DESCRIPTOR_TYPE) == DESCRIPTOR_TYPE;
}

/* The entry for `physical` at `target`, splitting any block on the way. */
static arch_pte_t *mapping_entry(uint64_t physical, unsigned int target) {
    arch_pte_t *table = kernel_root;
    uint64_t address = physical + KERNEL_DIRECT_BASE;
    for (unsigned int level = 0;; ++level) {
        arch_pte_t *entry = &table[arch_pt_index(address, level)];
        if (level == target)
            return entry;
        if (!is_table(*entry, level)) {
            arch_pte_t *child = page_alloc(0);
            if (child == NULL)
                return NULL;
            memset(child, 0, PAGE_SIZE);
            if ((*entry & AARCH64_PTE_VALID) != 0) {
                uint64_t base = aarch64_pte_address(*entry);
                uint64_t flags = *entry & ATTRIBUTES;
                uint64_t type = level + 1 == ARCH_PT_LEVELS - 1
                                    ? DESCRIPTOR_TYPE
                                    : DESCRIPTOR_BLOCK;
                for (size_t slot = 0; slot < ARCH_PT_ENTRIES; ++slot)
                    child[slot] =
                        (base + slot * arch_pt_span(level + 1)) | flags | type;
            }
            *entry = arch_pt_table(child);
        }
        table = phys_to_virt(aarch64_pte_address(*entry));
    }
}

static bool map_region(uint64_t physical, uint64_t size, uint64_t flags) {
    if (!range_valid(physical, size, DEVICE_LIMIT))
        return false;
    uint64_t end = ALIGN_UP(physical + size, PAGE_SIZE);
    physical = ALIGN_DOWN(physical, PAGE_SIZE);
    while (physical < end) {
        unsigned int level = ARCH_PT_LEVELS - 1;
        if ((physical & (arch_pt_span(2) - 1)) == 0 &&
            end - physical >= arch_pt_span(2))
            level = 2;
        arch_pte_t *entry = mapping_entry(physical, level);
        if (entry == NULL)
            return false;
        if (level == 2 && is_table(*entry, level)) {
            level = ARCH_PT_LEVELS - 1;
            entry = mapping_entry(physical, level);
            if (entry == NULL)
                return false;
        }
        *entry =
            physical | flags |
            (level == ARCH_PT_LEVELS - 1 ? DESCRIPTOR_TYPE : DESCRIPTOR_BLOCK);
        physical += arch_pt_span(level);
    }
    __asm__ volatile("dsb ishst\nisb" ::: "memory");
    return true;
}

bool arch_mmu_map_device(uint64_t physical, uint64_t size) {
    if (kernel_root == NULL)
        return aarch64_boot_map_device(physical, size);
    return map_region(physical, size, KERNEL_DEVICE);
}

static bool protect_region(const void *start, const void *end, uint64_t flags) {
    for (uint64_t physical = virt_to_phys(start); physical < virt_to_phys(end);
         physical += PAGE_SIZE) {
        arch_pte_t *entry = mapping_entry(physical, ARCH_PT_LEVELS - 1);
        if (entry == NULL)
            return false;
        *entry = flags != 0 ? physical | flags | DESCRIPTOR_TYPE : 0;
    }
    return true;
}

bool arch_kernel_memory_init(const struct boot_info *info) {
    kernel_root = page_alloc(0);
    if (kernel_root == NULL)
        return false;
    memset(kernel_root, 0, PAGE_SIZE);
    for (size_t index = 0; index < info->memory_count; ++index)
        if (!map_region(info->memory[index].base, info->memory[index].size,
                        KERNEL_DATA))
            return false;
    /* What the allocator never hands out but the kernel reads. */
    struct boot_region kept[] = {
        {info->initramfs.base, info->initramfs.size},
        {info->firmware.source == BOOT_FIRMWARE_DTB ? info->firmware.base : 0,
         info->firmware.source == BOOT_FIRMWARE_DTB ? info->firmware.size : 0}};
    for (size_t index = 0; index < ARRAY_SIZE(kept); ++index)
        if (kept[index].size != 0 &&
            !map_region(kept[index].base, kept[index].size, KERNEL_DATA))
            return false;
    for (size_t index = 0; index < info->reserved_count; ++index)
        if (!map_region(info->reserved[index].base, info->reserved[index].size,
                        KERNEL_DATA))
            return false;
    for (size_t index = 0; index < info->device_count; ++index)
        for (size_t region = 0; region < info->devices[index].resource_count;
             ++region) {
            const struct boot_resource *resource =
                &info->devices[index].resources[region];
            if (resource->type == BOOT_RESOURCE_MMIO &&
                !map_region(resource->base, resource->size, KERNEL_DEVICE))
                return false;
        }
    extern char _image_start[], _image_end[], _text_start[], _text_end[],
        _rodata_start[], _rodata_end[], _boot_stack_guard[];
    if (!map_region(virt_to_phys(_image_start),
                    (uintptr_t)_image_end - (uintptr_t)_image_start,
                    KERNEL_DATA) ||
        !protect_region(_text_start, _text_end, KERNEL_TEXT) ||
        !protect_region(_rodata_start, _rodata_end, KERNEL_RODATA) ||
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
    if (read_sysreg(ttbr1_el1) != virt_to_phys(kernel_root))
        aarch64_replace_ttbr1(virt_to_phys(kernel_root));
    arch_user_memory_cpu_init();
    arch_user_switch(NULL, 0);
}

const void *arch_empty_user_root(void) {
    extern char aarch64_zero_table[];
    return aarch64_zero_table;
}

bool arch_exception_fixup(struct arch_frame *frame) {
    struct fixup {
        uint64_t fault_pc;
        uint64_t recover_pc;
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
