#ifndef ARCH_AARCH64_H
#define ARCH_AARCH64_H
#include <arch/platform.h>
#include <aether/framebuffer.h>

#define read_sysreg(name)                                                      \
    ({                                                                         \
        uint64_t value_;                                                       \
        __asm__ volatile("mrs %0, " #name : "=r"(value_));                     \
        value_;                                                                \
    })
#define write_sysreg(name, value)                                              \
    __asm__ volatile("msr " #name ", %0" ::"r"((uint64_t)(value)) : "memory")
#define isb() __asm__ volatile("isb" ::: "memory")

#define MPIDR_AFFINITY_MASK UINT64_C(0xff00ffffff)

/* What the EFI stub hands the kernel: everything found before boot services
   ended, in physical addresses. */
struct aarch64_boot {
    uint64_t image_base;
    uint64_t rsdp;
    uint64_t dtb;
    uint64_t dtb_size;
    uint64_t initrd;
    uint64_t initrd_size;
    struct boot_region memory[BOOT_MAX_REGIONS];
    size_t memory_count;
    struct boot_region reserved[BOOT_MAX_REGIONS];
    size_t reserved_count;
    struct aether_framebuffer_info framebuffer;
    /* Wall clock seconds from GetTime, and the counter when it was read. */
    uint64_t epoch;
    uint64_t epoch_counter;
    size_t command_line_size;
    char command_line[BOOT_COMMAND_LINE_MAX + 1];
};

/* The boot translation tables, kept for secondary processors. */
extern uint64_t aarch64_boot_ttbr0;
extern uint64_t aarch64_boot_ttbr1;
extern uint64_t aarch64_boot_tcr;

/* Map a device window into the live boot tables before the final ones exist. */
bool aarch64_boot_map_device(uint64_t physical, uint64_t size);
/* Switch TTBR1 through the identity map, so no two block sizes ever meet. */
void aarch64_replace_ttbr1(uint64_t ttbr1);

/* PSCI over the conduit the firmware named. */
#define PSCI_CPU_OFF UINT64_C(0x84000002)
#define PSCI_CPU_ON UINT64_C(0xc4000003)
#define PSCI_SYSTEM_OFF UINT64_C(0x84000008)
#define PSCI_SYSTEM_RESET UINT64_C(0x84000009)
int64_t aarch64_psci(uint64_t function, uint64_t first, uint64_t second,
                     uint64_t third);

/* The generic interrupt controller's view of the timer and IPIs. */
#define GIC_SPURIOUS 1020U
uint32_t aarch64_gic_acknowledge(void);
void aarch64_gic_end(uint32_t interrupt);
void aarch64_gic_send_sgi(uint8_t targets, unsigned int interrupt);
uint32_t aarch64_timer_interrupt(void);

void aarch64_cache_clean(const void *start, size_t length);
void aarch64_cache_clean_invalidate(const void *start, size_t length);

#endif
