#include <arch/io.h>
#include <arch/platform.h>

static struct boot_power_interface power;

void arch_power_init(const struct boot_info *info) { power = info->power; }

NORETURN void arch_halt(void) {
    (void)arch_irq_save();
    for (;;)
        __asm__ volatile("hlt");
}

NORETURN void arch_shutdown(void) {
    (void)arch_irq_save();
    if (power.present) {
        if (power.pm1a_control != 0)
            io_write16(
                power.pm1a_control,
                (uint16_t)(BOOT_PM1_SLP_EN | ((uint16_t)power.sleep_type
                                              << BOOT_PM1_SLP_TYP_SHIFT)));
        else if (power.reset.type == BOOT_RESOURCE_IOPORT &&
                 power.reset.base <= UINT16_MAX)
            io_write8((uint16_t)power.reset.base, power.reset_value);
        else if (power.reset.type == BOOT_RESOURCE_MMIO &&
                 range_valid(power.reset.base, 1, PHYSICAL_LIMIT))
            *(volatile uint8_t *)phys_to_virt(power.reset.base) =
                power.reset_value;
    }
    arch_halt();
}
