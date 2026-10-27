#include <arch/aarch64.h>
#include <arch/mmu.h>
#include <kernel/cpu.h>
#include <kernel/scheduler.h>
#include <aether/types.h>

const struct aarch64_boot *aarch64_boot_record(void);

#define SPCR_16550 0x00U
#define SPCR_PL011 0x03U
#define SPCR_SBSA_32BIT 0x0dU
#define SPCR_SBSA 0x0eU
#define PL011_DATA 0x00
#define PL011_FLAGS 0x18
#define PL011_TX_FULL 0x20U

#define GICD_CTLR 0x000
#define GICD_ISENABLER 0x100
#define GICD_ICENABLER 0x180
#define GICD_IPRIORITYR 0x400
#define GICD_ITARGETSR 0x800
#define GICD_SGIR 0xf00
#define GICC_CTLR 0x00
#define GICC_PMR 0x04
#define GICC_BPR 0x08
#define GICC_IAR 0x0c
#define GICC_EOIR 0x10
#define GIC_PRIORITY 0x80U
#define TIMER_DEFAULT_INTERRUPT 27U

static volatile uint8_t *uart;
static bool uart_pl011;
static uint8_t uart_shift;
static uint8_t uart_width;
static volatile uint8_t *distributor;
static volatile uint8_t *cpu_interface;
static uint32_t timer_interrupt = TIMER_DEFAULT_INTERRUPT;
static volatile uint32_t *rtc;
static bool psci_hvc;
static bool psci_present;
static uint64_t frequency;
static uint64_t origin;
static uint64_t interval;
static uint64_t deadline;
static uint32_t jitter[8];
static uint64_t jitter_ticks;

static volatile void *map_device(const struct boot_resource *resource) {
    if (resource->type != BOOT_RESOURCE_MMIO ||
        !range_valid(resource->base, resource->size, DEVICE_LIMIT) ||
        !arch_mmu_map_device(resource->base, resource->size))
        return NULL;
    return phys_to_virt(resource->base);
}

static uint32_t mmio_read32(volatile uint8_t *base, size_t offset) {
    uint32_t value = *(volatile uint32_t *)(base + offset);
    __asm__ volatile("dmb oshld" ::: "memory");
    return value;
}

static void mmio_write32(volatile uint8_t *base, size_t offset,
                         uint32_t value) {
    __asm__ volatile("dmb oshst" ::: "memory");
    *(volatile uint32_t *)(base + offset) = value;
}

static uint8_t uart_read(unsigned int index) {
    volatile uint8_t *address = uart + (index << uart_shift);
    uint8_t value =
        uart_width == 4 ? (uint8_t)*(volatile uint32_t *)address : *address;
    arch_barrier();
    return value;
}

static void uart_write(unsigned int index, uint8_t value) {
    volatile uint8_t *address = uart + (index << uart_shift);
    arch_barrier();
    if (uart_width == 4)
        *(volatile uint32_t *)address = value;
    else
        *address = value;
    arch_barrier();
}

bool arch_console_init(const struct boot_info *info) {
    const struct boot_device *device =
        boot_device_find(info, BOOT_DEVICE_SERIAL);
    if (device == NULL || device->resource_count < 1)
        return false;
    uint64_t kind = device->identifier;
    uart_pl011 =
        kind == SPCR_PL011 || kind == SPCR_SBSA || kind == SPCR_SBSA_32BIT;
    if (!uart_pl011 && kind != SPCR_16550 && kind != 0x12U)
        return false;
    uart_shift = uart_pl011 ? 0 : device->register_shift;
    uart_width = uart_pl011                    ? 4
                 : device->register_width != 0 ? device->register_width
                                               : 1;
    if (uart_width != 1 && uart_width != 4)
        return false;
    uart = map_device(&device->resources[0]);
    if (uart == NULL)
        return false;
    /* The firmware set up the baud rate and pins; keep them. */
    if (!uart_pl011) {
        uart_write(3, uart_read(3) & (uint8_t)~0x80U);
        uart_write(1, 0);
    }
    return true;
}

void arch_console_putc(char character) {
    if (uart == NULL)
        return;
    if (character == '\n')
        arch_console_putc('\r');
    if (uart_pl011) {
        while ((mmio_read32(uart, PL011_FLAGS) & PL011_TX_FULL) != 0)
            arch_relax();
        mmio_write32(uart, PL011_DATA, (uint8_t)character);
        return;
    }
    while ((uart_read(5) & 0x20) == 0)
        arch_relax();
    uart_write(0, (uint8_t)character);
}

/* GICv2: the distributor is shared, the CPU interface is banked. */
bool arch_interrupt_cpu_init(void) {
    if (distributor == NULL)
        return false;
    /* SGI 0 and the timer; the banked registers are this processor's. */
    uint32_t wanted = 1U | (1U << timer_interrupt);
    mmio_write32(distributor, GICD_ICENABLER, ~wanted);
    for (uint32_t interrupt = 0; interrupt < 32; interrupt += 4)
        mmio_write32(distributor, GICD_IPRIORITYR + interrupt,
                     GIC_PRIORITY * 0x01010101U);
    mmio_write32(distributor, GICD_ISENABLER, wanted);
    mmio_write32(cpu_interface, GICC_PMR, 0xff);
    mmio_write32(cpu_interface, GICC_BPR, 0);
    mmio_write32(cpu_interface, GICC_CTLR, 3);
    /* A uniprocessor GIC reads zero here; zero then means "myself". */
    arch_cpu_current()->arch.gic_target =
        (uint8_t)mmio_read32(distributor, GICD_ITARGETSR);
    return true;
}

bool arch_interrupt_init(const struct boot_info *info) {
    const struct boot_device *gic = NULL;
    for (size_t index = 0; index < info->device_count; ++index) {
        const struct boot_device *device = &info->devices[index];
        if (device->kind == BOOT_DEVICE_INTERRUPT_CONTROLLER &&
            device->resource_count >= 2 &&
            (device->identifier == 2 || device->identifier == 0))
            gic = device;
    }
    if (gic == NULL)
        return false;
    distributor = map_device(&gic->resources[0]);
    cpu_interface = map_device(&gic->resources[1]);
    if (distributor == NULL || cpu_interface == NULL)
        return false;
    const struct boot_device *timer = boot_device_find(info, BOOT_DEVICE_TIMER);
    if (timer != NULL && timer->interrupt_count >= 3 &&
        timer->interrupts[2].type == 1 && timer->interrupts[2].number < 16)
        timer_interrupt = timer->interrupts[2].number + 16;
    /* Nothing is routed to a shared interrupt: drivers poll. */
    uint32_t lines = ((mmio_read32(distributor, 0x004) & 31U) + 1) * 32;
    mmio_write32(distributor, GICD_CTLR, 0);
    for (uint32_t interrupt = 32; interrupt < lines; interrupt += 32)
        mmio_write32(distributor, GICD_ICENABLER + interrupt / 8, UINT32_MAX);
    mmio_write32(distributor, GICD_CTLR, 3);
    return arch_interrupt_cpu_init();
}

uint32_t aarch64_gic_acknowledge(void) {
    return mmio_read32(cpu_interface, GICC_IAR);
}

void aarch64_gic_end(uint32_t interrupt) {
    mmio_write32(cpu_interface, GICC_EOIR, interrupt);
}

void aarch64_gic_send_sgi(uint8_t targets, unsigned int interrupt) {
    __asm__ volatile("dsb ishst" ::: "memory");
    /* TargetListFilter 2 is "this processor only". */
    uint32_t value = targets != 0 ? (uint32_t)targets << 16 : 2U << 24;
    mmio_write32(distributor, GICD_SGIR, value | (interrupt & 15U));
}

uint32_t aarch64_timer_interrupt(void) { return timer_interrupt; }

bool arch_timer_init(const struct boot_info *info) {
    frequency = info->timebase_frequency;
    if (frequency < SCHED_TICK_HZ || frequency > UINT32_MAX)
        return false;
    origin = read_sysreg(cntvct_el0);
    interval = frequency / SCHED_TICK_HZ;
    arch_timer_rearm();
    return true;
}

/* How late each tick landed, folded for the timing entropy source. */
void arch_timer_jitter(uint32_t pool[8], uint64_t *ticks) {
    for (size_t index = 0; index < 8; ++index)
        pool[index] = jitter[index];
    *ticks = jitter_ticks;
}

void arch_timer_rearm(void) {
    isb();
    uint64_t next = read_sysreg(cntvct_el0) + interval;
    size_t slot = (size_t)(jitter_ticks & 7U);
    uint32_t folded = jitter[slot] ^ ((uint32_t)next - (uint32_t)deadline);
    folded *= UINT32_C(0x9e3779b1);
    jitter[slot] = folded ^ (folded >> 16);
    ++jitter_ticks;
    deadline = next;
    write_sysreg(cntv_cval_el0, next);
    write_sysreg(cntv_ctl_el0, 1);
    isb();
}

uint64_t arch_time_ns(void) {
    if (frequency == 0)
        return 0;
    isb();
    uint64_t elapsed = read_sysreg(cntvct_el0) - origin;
    return elapsed / frequency * UINT64_C(1000000000) +
           elapsed % frequency * UINT64_C(1000000000) / frequency;
}

bool arch_rtc_init(const struct boot_info *info) {
    const struct boot_device *device = boot_device_find(info, BOOT_DEVICE_RTC);
    if (device != NULL && device->resource_count == 1 &&
        device->resources[0].size >= 4)
        rtc = map_device(&device->resources[0]);
    return rtc != NULL || aarch64_boot_record()->epoch != 0;
}

/* A PL031 counts seconds; without one, the EFI time plus the counter. */
bool arch_rtc_seconds(uint64_t *seconds) {
    if (rtc != NULL) {
        *seconds = rtc[0];
        arch_barrier();
        return true;
    }
    const struct aarch64_boot *boot = aarch64_boot_record();
    uint64_t rate = read_sysreg(cntfrq_el0);
    if (boot->epoch == 0 || rate == 0)
        return false;
    *seconds =
        boot->epoch + (read_sysreg(cntvct_el0) - boot->epoch_counter) / rate;
    return true;
}

int64_t aarch64_psci(uint64_t function, uint64_t first, uint64_t second,
                     uint64_t third) {
    if (!psci_present)
        return -1;
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = first;
    register uint64_t x2 __asm__("x2") = second;
    register uint64_t x3 __asm__("x3") = third;
    if (psci_hvc)
        __asm__ volatile("hvc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::"x4", "x5",
                           "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                           "x14", "x15", "x16", "x17", "memory");
    else
        __asm__ volatile("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::"x4", "x5",
                           "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                           "x14", "x15", "x16", "x17", "memory");
    return (int64_t)x0;
}

void arch_power_init(const struct boot_info *info) {
    const struct boot_device *device =
        boot_device_find(info, BOOT_DEVICE_POWER);
    if (device == NULL)
        return;
    psci_present = true;
    psci_hvc = (device->flags & BOOT_DEVICE_POWER_HVC) != 0;
}

NORETURN void arch_shutdown(void) {
    (void)aarch64_psci(PSCI_SYSTEM_OFF, 0, 0, 0);
    arch_halt();
}

NORETURN void arch_halt(void) {
    (void)arch_irq_save();
    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}
