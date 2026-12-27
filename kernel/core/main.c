#include <arch/platform.h>
#include <arch/mmu.h>
#include <arch/thread.h>
#include <kernel/boot_info.h>
#include <kernel/log.h>
#include <kernel/cpu.h>
#include <kernel/page.h>
#include <kernel/info.h>
#include <kernel/boot.h>
#include <kernel/device.h>
#include <kernel/clock.h>

static struct boot_info boot;

NORETURN void kernel_main(const void *dtb, uint64_t boot_level) {
    if (!arch_boot_info(dtb, boot_level, &boot))
        arch_halt();
    if (!arch_console_init(&boot))
        arch_halt();
    arch_power_init(&boot);
    (void)boot_level;
    extern char _image_start[], _image_end[];
    struct boot_region image = {virt_to_phys(_image_start),
                                (uintptr_t)_image_end -
                                    (uintptr_t)_image_start};
    if (!page_init(&boot, image))
        kernel_fatal("physical memory initialization failed");
    if (!cpu_init(&boot))
        kernel_fatal("CPU topology initialization failed");
    if (!arch_kernel_memory_init(&boot))
        kernel_fatal("kernel page table initialization failed");
    arch_thread_cpu_init();
    if (!arch_interrupt_init(&boot))
        kernel_fatal("interrupt controller initialization failed");
    if (!arch_timer_init(&boot))
        kernel_fatal("timer initialization failed");
    if (!arch_rtc_init(&boot) || !clock_init())
        log_printf(LOG_WARN, "RTC unavailable");
    arch_irq_enable();
    size_t online = cpu_start_all();
    kernel_info_init(&boot);
    int devices = device_init(&boot);
    if (devices != AETHER_OK)
        log_printf(LOG_WARN, "device access disabled: invalid catalog (%d)",
                   devices);
    log_printf(LOG_INFO, "Aether: %zu/%zu CPUs online, %zu KiB free", online,
               cpu_count(), page_available() * (size_t)PAGE_SIZE / 1024);
    if (boot.initramfs.size != 0) {
        int result = boot_userspace(&boot);
        if (result != AETHER_OK)
            log_printf(LOG_ERROR, "initial userspace startup failed: %d",
                       result);
    } else {
        log_printf(LOG_WARN, "no initramfs: nothing to start");
    }
    cpu_idle();
}
