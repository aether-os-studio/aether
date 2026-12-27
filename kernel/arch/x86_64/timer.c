#include <arch/platform.h>
#include <arch/cpu.h>
#include <kernel/cpu.h>
#include <kernel/scheduler.h>
#include <kernel/wait.h>

#define IA32_TSC_DEADLINE UINT32_C(0x6e0)
#define APIC_LVT_TIMER 0x320
#define APIC_TIMER_INITIAL 0x380
#define APIC_TIMER_CURRENT 0x390
#define APIC_TIMER_DIVIDE 0x3e0
#define APIC_TIMER_VECTOR 0x40
#define APIC_TIMER_DEADLINE (2U << 17)
#define APIC_TIMER_MASK (1U << 16)
#define NANOSECONDS_PER_SECOND UINT64_C(1000000000)
#define SCHED_TICK_NS (NANOSECONDS_PER_SECOND / SCHED_TICK_HZ)

static uint64_t tsc_frequency;
static uint64_t tsc_origin;

/* Counts to nanoseconds without dividing. */
#define TSC_SCALE_SHIFT 32
static uint64_t tsc_scale;
static uint64_t apic_frequency;
static bool deadline_timer;

static uint64_t scale_from(uint64_t frequency) {
    return (uint64_t)(((unsigned __int128)1 << TSC_SCALE_SHIFT) *
                          UINT64_C(1000000000) +
                      frequency / 2) /
           frequency;
}

void x86_apic_write(uint32_t offset, uint32_t value);
uint32_t x86_apic_read(uint32_t offset);

static uint64_t counter_read(void) {
    uint32_t low, high;
    __asm__ volatile("lfence\nrdtsc" : "=a"(low), "=d"(high) : : "memory");
    return (uint64_t)high << 32 | low;
}

static uint32_t cpuid_maximum(void) {
    uint32_t eax = 0, ebx, ecx = 0, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    return eax;
}

static uint64_t cpuid_frequency(void) {
    uint32_t maximum = cpuid_maximum();
    uint32_t eax, ebx, ecx, edx;
    if (maximum >= 0x15) {
        eax = 0x15;
        ecx = 0;
        __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
        if (eax != 0 && ebx != 0 && ecx != 0)
            return (uint64_t)ecx * ebx / eax;
    }
    if (maximum >= 0x16) {
        eax = 0x16;
        ecx = 0;
        __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
        if ((eax & 0xffff) != 0)
            return (uint64_t)(eax & 0xffff) * 1000000;
    }
    return 0;
}

static uint64_t hpet_calibrate(const struct boot_info *info) {
    const struct boot_resource *resource = NULL;
    for (size_t index = 0; index < info->device_count; ++index) {
        const struct boot_device *timer = &info->devices[index];
        if (timer->kind != BOOT_DEVICE_TIMER)
            continue;
        for (size_t candidate = 0; candidate < timer->resource_count;
             ++candidate) {
            if (timer->resources[candidate].type == BOOT_RESOURCE_MMIO &&
                range_valid(timer->resources[candidate].base, 0x100,
                            PHYSICAL_LIMIT)) {
                resource = &timer->resources[candidate];
                break;
            }
        }
        if (resource != NULL)
            break;
    }
    if (resource == NULL)
        return 0;
    volatile uint64_t *registers = phys_to_virt(resource->base);
    uint64_t capabilities = registers[0];
    uint64_t period = capabilities >> 32;
    if (period == 0)
        return 0;
    registers[2] &= ~UINT64_C(1);
    registers[30] = 0;
    registers[2] |= 1;
    uint64_t ticks = (UINT64_C(1000000000000000) / period) / 100;
    uint64_t start_hpet = registers[30];
    uint64_t start_tsc = counter_read();
    while (registers[30] - start_hpet < ticks)
        arch_relax();
    uint64_t elapsed = counter_read() - start_tsc;
    return elapsed * 100;
}

bool arch_timer_init(const struct boot_info *info) {
    uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    deadline_timer = (ecx & (1U << 24)) != 0;
    tsc_frequency = cpuid_frequency();
    if (tsc_frequency == 0)
        tsc_frequency = hpet_calibrate(info);
    if (tsc_frequency < 10000)
        return false;
    tsc_scale = scale_from(tsc_frequency);
    tsc_origin = counter_read();
    if (!deadline_timer) {
        uint64_t window = tsc_frequency / 100;
        x86_apic_write(APIC_LVT_TIMER, APIC_TIMER_MASK | APIC_TIMER_VECTOR);
        x86_apic_write(APIC_TIMER_DIVIDE, 0x0b);
        x86_apic_write(APIC_TIMER_INITIAL, UINT32_MAX);
        uint64_t start = counter_read();
        while (counter_read() - start < window)
            arch_relax();
        uint32_t elapsed = UINT32_MAX - x86_apic_read(APIC_TIMER_CURRENT);
        x86_apic_write(APIC_TIMER_INITIAL, 0);
        if (elapsed < 100)
            return false;
        /* The APIC calibration window is 10 ms. */
        apic_frequency = (uint64_t)elapsed * 100;
    }
    arch_timer_rearm();
    return true;
}

static void program_timer(struct arch_cpu *cpu, uint64_t now,
                          uint64_t deadline) {
    uint64_t ns = deadline > now ? deadline - now : 0;
    uint64_t frequency = deadline_timer ? tsc_frequency : apic_frequency;
    uint64_t counts =
        (ns * frequency + NANOSECONDS_PER_SECOND - 1) / NANOSECONDS_PER_SECOND;
    cpu->timer_deadline = deadline;
    if (deadline_timer) {
        uint64_t cycles = counter_read() + MAX(counts, UINT64_C(1));
        __asm__ volatile("wrmsr"
                         :
                         : "c"(IA32_TSC_DEADLINE), "a"((uint32_t)cycles),
                           "d"((uint32_t)(cycles >> 32))
                         : "memory");
    } else {
        x86_apic_write(APIC_TIMER_INITIAL, (uint32_t)MAX(counts, UINT64_C(1)));
    }
}

void arch_timer_rearm(void) {
    struct arch_cpu *cpu = &arch_cpu_current()->arch;
    if (!deadline_timer)
        x86_apic_write(APIC_TIMER_DIVIDE, 0x0b);
    x86_apic_write(APIC_LVT_TIMER,
                   APIC_TIMER_VECTOR |
                       (deadline_timer ? APIC_TIMER_DEADLINE : 0));
    uint64_t now = arch_time_ns();
    cpu->timer_tick = now + SCHED_TICK_NS;
    program_timer(cpu, now, cpu->timer_tick);
}

void arch_timer_interrupt(void) {
    struct cpu *cpu = arch_cpu_current();
    struct arch_cpu *timer = &cpu->arch;
    uint64_t now = arch_time_ns();
    bool early = timer->timer_deadline < timer->timer_tick;
    if (now >= timer->timer_tick) {
        timer->timer_tick = now + SCHED_TICK_NS;
        atomic_fetch_add_explicit(&cpu->timer_ticks, 1, memory_order_relaxed);
        scheduler_tick();
    } else {
        wait_expire(now);
    }
    /* A CPU handling a short wait can cover the next one, without making
     * every CPU's ordinary scheduling tick follow the global wait queue. */
    uint64_t deadline = timer->timer_tick;
    if (early)
        deadline = MIN(deadline, wait_next_deadline());
    program_timer(timer, arch_time_ns(), deadline);
}

void arch_timer_wait_deadline(uint64_t deadline) {
    /* The wait lock keeps local interrupts disabled through registration. */
    struct arch_cpu *cpu = &arch_cpu_current()->arch;
    if (deadline < cpu->timer_deadline)
        program_timer(cpu, arch_time_ns(), deadline);
}

uint64_t arch_time_ns(void) {
    if (tsc_frequency == 0)
        return 0;
    uint64_t elapsed = counter_read() - tsc_origin;
    return (uint64_t)(((unsigned __int128)elapsed * tsc_scale) >>
                      TSC_SCALE_SHIFT);
}
