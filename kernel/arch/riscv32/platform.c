#include <arch/platform.h>
#include <arch/sbi.h>
#include <kernel/scheduler.h>

static volatile uint8_t *uart;
static uint8_t uart_shift;
static uint8_t uart_width;
static volatile uint32_t *rtc;
static uint64_t frequency;
static uint64_t origin;
static uint64_t interval;
#if AETHER_ENTROPY_TIMING
static uint64_t deadline;
static uint32_t jitter[8];
static uint64_t jitter_ticks;
#endif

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
    if (device == NULL || device->resource_count != 1 ||
        device->register_shift > 4 ||
        (device->register_width != 1 && device->register_width != 4) ||
        (device->register_width == 4 &&
         (device->register_shift < 2 ||
          (device->resources[0].base & 3) != 0)) ||
        device->resources[0].size <
            (UINT64_C(7) << device->register_shift) + device->register_width ||
        !range_valid(device->resources[0].base, device->resources[0].size,
                     PHYSICAL_LIMIT))
        return false;

    uart = phys_to_virt(device->resources[0].base);
    uart_shift = device->register_shift;
    uart_width = device->register_width;
    /* Preserve the baud rate and pin/clock setup supplied by the bootloader. */
    uart_write(3, uart_read(3) & (uint8_t)~0x80U);
    uart_write(1, 0);
    return true;
}

void arch_console_putc(char character) {
    if (uart == NULL)
        return;
    if (character == '\n')
        arch_console_putc('\r');
    while ((uart_read(5) & 0x20) == 0)
        arch_relax();
    arch_barrier();
    uart_write(0, (uint8_t)character);
    arch_barrier();
}

bool arch_interrupt_cpu_init(void) {
    __asm__ volatile("csrw sie, %0" ::"r"(UINT32_C(0x22)) : "memory");
    return true;
}

bool arch_interrupt_init(const struct boot_info *info) {
    (void)info;
    return arch_interrupt_cpu_init();
}

/* Everything is a supervisor interrupt here, so an ack names none of them. */
uint32_t arch_interrupt_ack(void) { return UINT32_MAX; }
void arch_interrupt_end(uint32_t interrupt) { (void)interrupt; }
void arch_interrupt_disable(uint32_t interrupt) { (void)interrupt; }
bool arch_interrupt_is_timer(uint32_t interrupt) { return interrupt == 5; }

/* The time CSRs are one 32-bit word each here, so the high word has to be
 * read twice around the low one to notice a carry. */
static uint32_t time_low(void) {
    uint32_t value;
    __asm__ volatile("rdtime %0" : "=r"(value));
    return value;
}

static uint32_t time_high(void) {
    uint32_t value;
    __asm__ volatile("rdtimeh %0" : "=r"(value));
    return value;
}

static uint64_t time_read(void) {
    uint32_t high, confirm, low;
    do {
        high = time_high();
        low = time_low();
        confirm = time_high();
    } while (confirm != high);
    return ((uint64_t)confirm << 32) | low;
}

bool arch_timer_init(const struct boot_info *info) {
    frequency = info->timebase_frequency;
    if (frequency < SCHED_TICK_HZ || frequency > UINT32_MAX)
        return false;

    origin = time_read();
    interval = frequency / SCHED_TICK_HZ;
    arch_timer_rearm();
    return true;
}

#if AETHER_ENTROPY_TIMING
/* The residuals `arch_timer_jitter` hands over. A tick lands where the
 * caches, the bus and whatever else is moving at the time put it rather
 * than where it was asked to land. */
void arch_timer_jitter(uint32_t pool[8], uint64_t *ticks) {
    for (size_t index = 0; index < 8; ++index)
        pool[index] = jitter[index];
    *ticks = jitter_ticks;
}
#endif

void arch_timer_rearm(void) {
    uint64_t next = time_read() + interval;
#if AETHER_ENTROPY_TIMING
    /* How late the tick that just ran was against the deadline it was
     * handed, mixed into the pool slot this tick owns. */
    size_t slot = (size_t)(jitter_ticks & 7U);
    uint32_t residual = (uint32_t)next - (uint32_t)deadline;
    uint32_t folded = jitter[slot] ^ residual;
    folded *= UINT32_C(0x9e3779b1);
    jitter[slot] = folded ^ (folded >> 16);
    ++jitter_ticks;
    deadline = next;
#endif
    (void)sbi_call(SBI_TIME, 0, (uint32_t)next, (uint32_t)(next >> 32), 0, 0);
}

uint64_t arch_time_ns(void) {
    if (frequency == 0)
        return 0;
    uint64_t elapsed = time_read() - origin;
    return elapsed / frequency * UINT64_C(1000000000) +
           elapsed % frequency * UINT64_C(1000000000) / frequency;
}

bool arch_rtc_init(const struct boot_info *info) {
    const struct boot_device *device = boot_device_find(info, BOOT_DEVICE_RTC);
    if (device == NULL || device->resource_count != 1 ||
        device->resources[0].size < 8)
        return false;
    rtc = phys_to_virt(device->resources[0].base);
    return true;
}

bool arch_rtc_seconds(uint64_t *seconds) {
    if (rtc == NULL)
        return false;
    uint32_t low = rtc[0];
    arch_barrier();
    uint32_t high = rtc[1];
    *seconds = (((uint64_t)high << 32) | low) / UINT64_C(1000000000);
    return true;
}

void arch_power_init(const struct boot_info *info) { (void)info; }

NORETURN void arch_shutdown(void) {
    (void)sbi_call(SBI_SRST, 0, 0, 0, 0, 0);
    arch_halt();
}

NORETURN void arch_halt(void) {
    (void)arch_irq_save();
    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}
