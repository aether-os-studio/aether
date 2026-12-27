#include <arch/platform.h>
#include <arch/io.h>
#include <kernel/cpu.h>
#include <kernel/log.h>

#define IA32_APIC_BASE UINT32_C(0x1b)
#define APIC_BASE_ENABLE (UINT64_C(1) << 11)
#define APIC_BASE_X2APIC (UINT64_C(1) << 10)
#define X2APIC_MSR(offset) (UINT32_C(0x800) + (offset) / 16)
#define APIC_EOI 0x0b0
#define APIC_SPURIOUS 0x0f0
#define APIC_LVT_TIMER 0x320
#define APIC_LVT_THERMAL 0x330
#define APIC_LVT_PERFORMANCE 0x340
#define APIC_LVT_LINT0 0x350
#define APIC_LVT_LINT1 0x360
#define APIC_LVT_ERROR 0x370
#define APIC_ICR 0x300
#define APIC_ICR_HIGH 0x310
#define APIC_MASK (1U << 16)
#define APIC_SPURIOUS_VECTOR 0xff
#define APIC_TIMER_VECTOR 0x40
#define APIC_IPI_BASE 0x41
#define AP_TRAMPOLINE_BASE UINT64_C(0x8000)

static bool x2apic_available;
static uint8_t *trampoline;
/* The register page of the memory mapped mode; NULL selects the x2APIC
 * model, where a register is a model specific register, not an offset. */
static volatile uint32_t *apic_registers;

extern const uint8_t x86_trampoline_start[], x86_trampoline_end[];
extern const uint8_t x86_trampoline_cr3[], x86_trampoline_stack[];
extern const uint8_t x86_trampoline_cpu[], x86_trampoline_entry[];
uint64_t arch_kernel_root_physical(void);

static uint64_t msr_read(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return (uint64_t)high << 32 | low;
}

static void msr_write(uint32_t msr, uint64_t value) {
    __asm__ volatile("wrmsr"
                     :
                     : "c"(msr), "a"((uint32_t)value),
                       "d"((uint32_t)(value >> 32))
                     : "memory");
}

void x86_apic_write(uint32_t offset, uint32_t value) {
    if (apic_registers != NULL)
        apic_registers[offset / 4] = value;
    else
        msr_write(X2APIC_MSR(offset), value);
}

uint32_t x86_apic_read(uint32_t offset) {
    if (apic_registers != NULL)
        return apic_registers[offset / 4];
    return (uint32_t)msr_read(X2APIC_MSR(offset));
}

/* The command register is one register in the x2APIC model and two in the
 * memory mapped one, where the destination is written before the command. */
static void apic_command_write(uint64_t value) {
    if (apic_registers != NULL) {
        /* The destination sits in the top byte here, where the x2APIC model
         * carries it in the whole high half. */
        apic_registers[APIC_ICR_HIGH / 4] = (uint32_t)(value >> 32) << 24;
        apic_registers[APIC_ICR / 4] = (uint32_t)value;
        return;
    }
    /* An x2APIC WRMSR is non-serializing. Publish the interrupt's payload
     * before the destination can run its handler. */
    __asm__ volatile("mfence\n\tlfence" ::: "memory");
    msr_write(X2APIC_MSR(APIC_ICR), value);
}

bool arch_interrupt_cpu_init(void) {
    uint64_t base = msr_read(IA32_APIC_BASE);
    base |= APIC_BASE_ENABLE;
    if (apic_registers == NULL)
        base |= APIC_BASE_X2APIC;
    msr_write(IA32_APIC_BASE, base);
    x86_apic_write(APIC_SPURIOUS, (1U << 8) | APIC_SPURIOUS_VECTOR);
    x86_apic_write(APIC_LVT_TIMER, APIC_MASK | APIC_TIMER_VECTOR);
    x86_apic_write(APIC_LVT_THERMAL, APIC_MASK);
    x86_apic_write(APIC_LVT_PERFORMANCE, APIC_MASK);
    x86_apic_write(APIC_LVT_LINT0, APIC_MASK);
    x86_apic_write(APIC_LVT_LINT1, APIC_MASK);
    x86_apic_write(APIC_LVT_ERROR, APIC_MASK);
    arch_cpu_current()->arch.apic_id = (uint32_t)arch_cpu_id();
    return true;
}

/* The interrupt controller's register page, which the kernel's device memory
 * mapping already covers. */
static bool apic_page_find(const struct boot_device *controller) {
    for (size_t resource = 0; resource < controller->resource_count; ++resource)
        if (controller->resources[resource].type == BOOT_RESOURCE_MMIO &&
            controller->resources[resource].size >= 0x400) {
            apic_registers = (volatile uint32_t *)phys_to_virt(
                controller->resources[resource].base);
            return true;
        }
    return false;
}

bool arch_interrupt_init(const struct boot_info *info) {
    const struct boot_device *controller =
        boot_device_find(info, BOOT_DEVICE_INTERRUPT_CONTROLLER);
    if (controller == NULL)
        return false;
    uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    /* The register model is preferred: measured cheaper than the memory
     * mapped page under every hypervisor this kernel has run under. */
    x2apic_available = (ecx & (1U << 21)) != 0;
    bool memory_mapped = !x2apic_available;
    if (memory_mapped && !apic_page_find(controller)) {
        if (!x2apic_available)
            return false;
        memory_mapped = false;
    }
    size_t trampoline_size =
        (size_t)(x86_trampoline_end - x86_trampoline_start);
    if (trampoline_size > PAGE_SIZE)
        return false;
    io_write8(0x21, 0xff);
    io_write8(0xa1, 0xff);
    trampoline = phys_to_virt(AP_TRAMPOLINE_BASE);
    memcpy(trampoline, x86_trampoline_start, trampoline_size);
    uint64_t root_physical = arch_kernel_root_physical();
    if (root_physical > UINT32_MAX)
        return false;
    uint32_t root = (uint32_t)root_physical;
    memcpy(trampoline + (x86_trampoline_cr3 - x86_trampoline_start), &root,
           sizeof(root));
    return arch_interrupt_cpu_init();
}

uint32_t arch_interrupt_ack(void) { return APIC_SPURIOUS_VECTOR; }

void arch_interrupt_end(uint32_t interrupt) {
    if (interrupt != APIC_SPURIOUS_VECTOR)
        x86_apic_write(APIC_EOI, 0);
}

void arch_interrupt_disable(uint32_t interrupt) { (void)interrupt; }

bool arch_interrupt_is_timer(uint32_t interrupt) {
    return interrupt == APIC_TIMER_VECTOR;
}

bool arch_ipi_send(uint64_t identifier, unsigned int interrupt) {
    if (identifier > UINT32_MAX || interrupt > IPI_STOP)
        return false;
    apic_command_write(identifier << 32 | (APIC_IPI_BASE + interrupt));
    return true;
}

int64_t arch_cpu_start(uint64_t identifier, struct cpu *cpu) {
    if (trampoline == NULL || identifier > UINT32_MAX || cpu == NULL)
        return -1;
    uintptr_t stack = cpu->stack_top;
    uintptr_t pointer = (uintptr_t)cpu;
    uintptr_t entry = (uintptr_t)cpu_secondary_main;
    memcpy(trampoline + (x86_trampoline_stack - x86_trampoline_start), &stack,
           sizeof(stack));
    memcpy(trampoline + (x86_trampoline_cpu - x86_trampoline_start), &pointer,
           sizeof(pointer));
    memcpy(trampoline + (x86_trampoline_entry - x86_trampoline_start), &entry,
           sizeof(entry));
    arch_barrier();

    uint64_t destination = identifier << 32;
    apic_command_write(destination | UINT32_C(0x0000c500));
    uint64_t deadline = arch_time_ns() + UINT64_C(10000000);
    while (arch_time_ns() < deadline)
        arch_relax();
    apic_command_write(destination | UINT32_C(0x00008500));
    deadline = arch_time_ns() + UINT64_C(200000);
    while (arch_time_ns() < deadline)
        arch_relax();
    uint64_t startup =
        UINT32_C(0x00000600) | (uint32_t)(AP_TRAMPOLINE_BASE >> 12);
    apic_command_write(destination | startup);
    deadline = arch_time_ns() + UINT64_C(200000);
    while (arch_time_ns() < deadline)
        arch_relax();
    apic_command_write(destination | startup);
    return 0;
}

NORETURN void arch_cpu_off(void) { arch_halt(); }
