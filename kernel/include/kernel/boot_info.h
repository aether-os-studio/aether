#ifndef KERNEL_BOOT_INFO_H
#define KERNEL_BOOT_INFO_H

#include <kernel/base.h>
#include <aether/framebuffer.h>

#define BOOT_MAX_REGIONS 32
#define BOOT_MAX_DEVICES 64
#define BOOT_MAX_CPUS 256
#define BOOT_MAX_DEVICE_RESOURCES 4
#define BOOT_MAX_DEVICE_INTERRUPTS 16
#define BOOT_MAX_IRQ_OVERRIDES 32

#define BOOT_COMMAND_LINE_MAX 4096

enum boot_firmware_source {
    BOOT_FIRMWARE_NONE,
    BOOT_FIRMWARE_DTB,
    BOOT_FIRMWARE_ACPI
};

enum boot_resource_type {
    BOOT_RESOURCE_MMIO,
    BOOT_RESOURCE_IOPORT,
    BOOT_RESOURCE_PCI_CONFIG
};

struct boot_region {
    uint64_t base;
    uint64_t size;
};

struct boot_blob {
    enum boot_firmware_source source;
    const void *data;
    uint64_t base;
    uint64_t size;
};

struct boot_resource {
    enum boot_resource_type type;
    uint32_t flags;
    uint64_t base;
    uint64_t size;
};

struct boot_interrupt {
    uint32_t controller;
    uint32_t number;
    uint32_t flags;
    uint32_t type;
};

struct boot_irq_override {
    uint8_t source;
    uint8_t reserved;
    uint16_t flags;
    uint32_t global_system_interrupt;
};

/* PM1 control register bits (ACPI 6.x, 4.8.3.2.1) and the SLP_TYPa value that
 * selects the S5 "soft off" state. */
#define BOOT_PM1_SLP_EN UINT16_C(0x2000)
#define BOOT_PM1_SLP_TYP_SHIFT 10
#define BOOT_SLEEP_TYPE_S5 UINT8_C(5)

struct boot_power_interface {
    bool present;
    struct boot_resource reset;
    uint8_t reset_value;
    uint16_t sci_interrupt;
    /* The ACPI sleep path: writing SLP_TYPa | SLP_EN to the PM1a control block
     * is what actually powers a PC off. */
    uint16_t pm1a_control;
    uint8_t sleep_type;
};

enum boot_device_kind {
    BOOT_DEVICE_SERIAL,
    BOOT_DEVICE_INTERRUPT_CONTROLLER,
    BOOT_DEVICE_RTC,
    BOOT_DEVICE_TIMER,
    BOOT_DEVICE_POWER,
    BOOT_DEVICE_VIRTIO_MMIO,
    BOOT_DEVICE_PCI_HOST,
    BOOT_DEVICE_PCI_FUNCTION,
    /* The VideoCore property mailbox of Broadcom SoCs. */
    BOOT_DEVICE_FIRMWARE_MAILBOX,
    BOOT_DEVICE_OTHER
};

#define BOOT_DEVICE_POWER_HVC UINT32_C(1)
/* PCI host flags: spread-spectrum clocking wanted on the link. */
#define BOOT_DEVICE_PCI_SSC UINT32_C(2)

/* Which register interface a PCI host speaks. */
enum boot_pci_controller {
    BOOT_PCI_ECAM,
    BOOT_PCI_BRCMSTB,
};

#define BOOT_MAX_PCI_WINDOWS 4

/* PCI space bits of a window, as the high cell of a DT PCI address. */
#define BOOT_PCI_WINDOW_IO UINT32_C(0x01000000)
#define BOOT_PCI_WINDOW_MEMORY32 UINT32_C(0x02000000)
#define BOOT_PCI_WINDOW_MEMORY64 UINT32_C(0x03000000)
#define BOOT_PCI_WINDOW_SPACE UINT32_C(0x03000000)
#define BOOT_PCI_WINDOW_PREFETCH UINT32_C(0x40000000)

/* `pci` on the bus side is `cpu` on the processor side. */
struct boot_pci_window {
    uint32_t flags;
    uint64_t pci;
    uint64_t cpu;
    uint64_t size;
};

struct boot_device {
    enum boot_device_kind kind;
    uint32_t flags;
    uint8_t register_shift;
    uint8_t register_width;
    struct boot_resource resources[BOOT_MAX_DEVICE_RESOURCES];
    size_t resource_count;
    struct boot_interrupt interrupts[BOOT_MAX_DEVICE_INTERRUPTS];
    size_t interrupt_count;
    uint64_t identifier;
    uint16_t pci_segment;
    uint8_t pci_bus;
    uint8_t pci_bus_end;
    uint8_t pci_slot;
    uint8_t pci_function;
    uint16_t pci_vendor;
    uint16_t pci_device;
    uint32_t pci_class;
    enum boot_pci_controller pci_controller;
    /* 0 leaves the link speed to the hardware. */
    uint8_t pci_max_speed;
    /* Processor-to-bus windows, then bus-to-memory windows. */
    struct boot_pci_window pci_outbound[BOOT_MAX_PCI_WINDOWS];
    size_t pci_outbound_count;
    struct boot_pci_window pci_inbound[BOOT_MAX_PCI_WINDOWS];
    size_t pci_inbound_count;
};

struct boot_info {
    struct boot_region memory[BOOT_MAX_REGIONS];
    size_t memory_count;
    struct boot_region reserved[BOOT_MAX_REGIONS];
    size_t reserved_count;
    struct boot_device devices[BOOT_MAX_DEVICES];
    size_t device_count;
    struct boot_blob firmware;
    struct boot_region initramfs;
    struct boot_power_interface power;
    struct aether_framebuffer_info framebuffer;
    struct boot_irq_override irq_overrides[BOOT_MAX_IRQ_OVERRIDES];
    size_t irq_override_count;
    const char *command_line;
    size_t command_line_size;
    size_t cpu_count;
    uint64_t cpu_ids[BOOT_MAX_CPUS];
    uint64_t timebase_frequency;
};

static inline const struct boot_device *
boot_device_find(const struct boot_info *info, enum boot_device_kind kind) {
    if (info == NULL)
        return NULL;
    for (size_t index = 0; index < info->device_count; ++index) {
        if (info->devices[index].kind == kind)
            return &info->devices[index];
    }
    return NULL;
}

#endif
