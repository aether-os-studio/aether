#include <arch/aarch64.h>
#include <kernel/acpi.h>
#include <kernel/cpu.h>
#include <kernel/fdt.h>

void aarch64_boot_tables_relocated(void);
const struct aarch64_boot *aarch64_boot_record(void);

static const void *acpi_map(uint64_t address, size_t size, void *context) {
    (void)context;
    if (!range_valid(address, size, PHYSICAL_LIMIT))
        return NULL;
    return phys_to_virt(address);
}

static bool command_has(const char *line, size_t size, const char *word) {
    size_t length = strlen(word);
    for (size_t start = 0; start + length <= size; ++start)
        if ((start == 0 || line[start - 1] == ' ') &&
            memcmp(line + start, word, length) == 0 &&
            (start + length == size || line[start + length] == ' '))
            return true;
    return false;
}

static bool add_reserved(struct boot_info *info, struct boot_region region) {
    if (info->reserved_count == BOOT_MAX_REGIONS)
        return false;
    info->reserved[info->reserved_count++] = region;
    return true;
}

bool arch_boot_info(const void *argument, uint64_t boot_level,
                    struct boot_info *info) {
    (void)boot_level;
    aarch64_boot_tables_relocated();
    const struct aarch64_boot *boot = argument;
    if (boot == NULL || info == NULL)
        return false;
    bool acpi =
        boot->rsdp != 0 &&
        (boot->dtb == 0 || command_has(boot->command_line,
                                       boot->command_line_size, "acpi=force"));
    if (acpi) {
        memset(info, 0, sizeof(*info));
        struct acpi_mapper mapper = {.map = acpi_map};
        if (acpi_scan(&mapper, boot->rsdp, info) != ACPI_OK)
            return false;
    } else {
        struct fdt tree;
        if (fdt_open(&tree, phys_to_virt(boot->dtb), boot->dtb_size) != FDT_OK)
            return false;
        tree.pci_hosts = true;
        if (fdt_scan(&tree, info) != FDT_OK)
            return false;
        info->firmware.base = boot->dtb;
    }
    /* The EFI map is the memory truth; device tree memory nodes may be stale.
     */
    memcpy(info->memory, boot->memory,
           boot->memory_count * sizeof(*info->memory));
    info->memory_count = boot->memory_count;
    for (size_t index = 0; index < boot->reserved_count; ++index)
        if (!add_reserved(info, boot->reserved[index]))
            return false;
    if (boot->initrd_size != 0)
        info->initramfs = (struct boot_region){boot->initrd, boot->initrd_size};
    if (boot->command_line_size != 0) {
        info->command_line = boot->command_line;
        info->command_line_size = boot->command_line_size;
    }
    if (aether_framebuffer_valid(&boot->framebuffer))
        info->framebuffer = boot->framebuffer;
    if (info->timebase_frequency == 0)
        info->timebase_frequency = read_sysreg(cntfrq_el0);
    /* Logical processor zero is the one booting. */
    uint64_t boot_cpu = arch_cpu_id();
    for (size_t index = 0; index < info->cpu_count; ++index) {
        if ((info->cpu_ids[index] & MPIDR_AFFINITY_MASK) == boot_cpu) {
            info->cpu_ids[index] = info->cpu_ids[0];
            info->cpu_ids[0] = boot_cpu;
            return true;
        }
    }
    if (info->cpu_count != 0)
        return false;
    info->cpu_ids[0] = boot_cpu;
    info->cpu_count = 1;
    return true;
}

uint64_t arch_cpu_id(void) {
    return read_sysreg(mpidr_el1) & MPIDR_AFFINITY_MASK;
}

int64_t arch_cpu_start(uint64_t identifier, struct cpu *cpu) {
    extern char secondary_entry[];
    /* The new processor reads its record with the MMU and caches off. */
    aarch64_cache_clean(cpu, sizeof(*cpu));
    int64_t result =
        aarch64_psci(PSCI_CPU_ON, identifier, virt_to_phys(secondary_entry),
                     virt_to_phys(cpu));
    return result;
}

NORETURN void arch_cpu_off(void) {
    (void)aarch64_psci(PSCI_CPU_OFF, 0, 0, 0);
    arch_halt();
}

bool arch_ipi_send(uint64_t identifier, unsigned int interrupt) {
    if (interrupt > IPI_STOP)
        return false;
    for (size_t index = 0; index < cpu_count(); ++index) {
        struct cpu *cpu = cpu_get(index);
        if (cpu->hardware_id != identifier)
            continue;
        atomic_fetch_or_explicit(&cpu->arch.ipi_pending, 1U << interrupt,
                                 memory_order_release);
        /* Zero is a uniprocessor GIC, where only "myself" is addressable. */
        if (cpu->arch.gic_target == 0 && cpu != arch_cpu_current())
            return false;
        aarch64_gic_send_sgi(cpu->arch.gic_target, 0);
        return true;
    }
    return false;
}
