#include <arch/platform.h>
#include <arch/pagetable.h>
#include <arch/sbi.h>
#include <arch/board.h>
#include <board.h>
#include <kernel/cpu.h>
#include <kernel/fdt.h>

static uint64_t boot_hart;

static bool boot_error(const char *message) {
    while (*message != 0)
        (void)sbi_call(1, 0, (uint8_t)*message++, 0, 0, 0);
    return false;
}

bool arch_boot_info(const void *argument, uint64_t hart,
                    struct boot_info *info) {
    boot_hart = hart;
    struct fdt tree;
    uint64_t physical = virt_to_phys(argument);
    if (argument == NULL || physical == 0) {
        physical = riscv_board_dtb();
        argument = phys_to_virt(physical);
    }

    if (physical == 0 || !range_valid(physical, 40, PHYSICAL_LIMIT))
        return boot_error("Aether: missing or invalid DTB address\r\n");

    size_t available =
        (size_t)MIN(UINT64_C(16) * 1024 * 1024, PHYSICAL_LIMIT - physical);
    if (fdt_open(&tree, argument, available) != FDT_OK ||
        fdt_scan(&tree, info) != FDT_OK)
        return boot_error("Aether: invalid DTB contents\r\n");

    info->firmware.base = physical;
    if (!riscv_board_boot(info, BOARD_INITRAMFS_LIMIT != 0
                                    ? phys_to_virt(BOARD_INITRAMFS_BASE)
                                    : NULL))
        return boot_error("Aether: board initramfs not found or firmware "
                          "reservation invalid\r\n");

    /* The generic boot tests and initial CPU affinity use logical CPU zero. */
    bool found = false;
    for (size_t index = 0; index < info->cpu_count; ++index) {
        if (info->cpu_ids[index] == hart) {
            info->cpu_ids[index] = info->cpu_ids[0];
            info->cpu_ids[0] = hart;
            found = true;
            break;
        }
    }
    if (!found)
        return false;

    return sbi_extension(SBI_TIME) &&
           (info->cpu_count == 1 ||
            (sbi_extension(SBI_HSM) && sbi_extension(SBI_IPI) &&
             sbi_extension(SBI_RFENCE)));
}

uint64_t arch_cpu_id(void) {
    struct cpu *cpu = arch_cpu_current();
    return cpu != NULL ? cpu->hardware_id : boot_hart;
}

static uint32_t physical_of(const void *address) {
    return (uint32_t)virt_to_phys(address);
}

int64_t arch_cpu_start(uint64_t identifier, struct cpu *cpu) {
    extern char secondary_entry[];
    return sbi_call(SBI_HSM, 0, (uint32_t)identifier,
                    physical_of(secondary_entry), physical_of(cpu), 0)
        .error;
}

NORETURN void arch_cpu_off(void) {
    (void)sbi_call(SBI_HSM, 1, 0, 0, 0, 0);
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
        return sbi_call(SBI_IPI, 0, 1U << (identifier % 32),
                        (uint32_t)(identifier - identifier % 32), 0, 0)
                   .error == 0;
    }
    return false;
}
