#include <aether/ddi.h>
#include "serial.h"
#include <aether/io.h>
#include <aether/syscall.h>

#define PL011_DATA 0x00
#define PL011_FLAGS 0x18
#define PL011_INTERRUPT_MASK 0x38
#define PL011_FLAG_BUSY (1U << 3)
#define PL011_FLAG_RX_EMPTY (1U << 4)
#define PL011_FLAG_TX_FULL (1U << 5)
#define PL011_FLAG_TX_EMPTY (1U << 7)
#define PL011_DATA_ERROR 0xf00U

static uint32_t read_register(const struct serial_device *device,
                              size_t offset) {
    uint32_t value = *(volatile uint32_t *)(device->registers + offset);
    aether_io_barrier();
    return value;
}

static void write_register(const struct serial_device *device, size_t offset,
                           uint32_t value) {
    aether_io_barrier();
    *(volatile uint32_t *)(device->registers + offset) = value;
    aether_io_barrier();
}

/* The firmware set the baud rate and line format; only interrupts go off. */
int pl011_open(struct serial_device *device, aether_handle_t authority,
               const struct aether_device_info *info) {
    if (info->resource != AETHER_DEVICE_RESOURCE_MMIO ||
        (info->address & 3) != 0 || info->size < 0x40)
        return AETHER_INVALID;
    struct ddi_mapping region;
    int status = ddi_map_region(authority, info,
                                AETHER_PROT_READ | AETHER_PROT_WRITE, &region);
    if (status)
        return status;
    *device = (struct serial_device){.memory = region.device,
                                     .mapping = region.address,
                                     .registers = region.registers,
                                     .registers32 = true,
                                     .pl011 = true,
                                     .size = region.mapped};
    write_register(device, PL011_INTERRUPT_MASK, 0);
    return AETHER_OK;
}

bool pl011_read(struct serial_device *device, unsigned char *byte) {
    if ((read_register(device, PL011_FLAGS) & PL011_FLAG_RX_EMPTY) != 0)
        return false;
    uint32_t value = read_register(device, PL011_DATA);
    if ((value & PL011_DATA_ERROR) != 0)
        return false;
    *byte = (unsigned char)value;
    return true;
}

bool pl011_write(struct serial_device *device, unsigned char byte) {
    if ((read_register(device, PL011_FLAGS) & PL011_FLAG_TX_FULL) != 0)
        return false;
    write_register(device, PL011_DATA, byte);
    return true;
}

bool pl011_idle(struct serial_device *device) {
    uint32_t flags = read_register(device, PL011_FLAGS);
    return (flags & PL011_FLAG_TX_EMPTY) != 0 && (flags & PL011_FLAG_BUSY) == 0;
}
