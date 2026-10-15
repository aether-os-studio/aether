#include "serial.h"
#include <aether/io.h>
#include <aether/syscall.h>

#define UART_DATA 0
#define UART_INTERRUPT_ENABLE 1
#define UART_FIFO_CONTROL 2
#define UART_LINE_CONTROL 3
#define UART_MODEM_CONTROL 4
#define UART_LINE_STATUS 5
#define UART_LINE_DLAB (1U << 7)
#define UART_LINE_DATA_READY (1U << 0)
#define UART_LINE_ERROR 0x1eU
#define UART_LINE_TX_EMPTY (1U << 5)
#define UART_LINE_TX_IDLE (1U << 6)

static uint8_t read_register(const struct serial_device *device,
                             uint16_t offset) {
    if (device->mapping != 0) {
        uint8_t value = *(volatile uint8_t *)(device->registers + offset);
        aether_io_barrier();
        return value;
    }
    return aether_io_read8((uint16_t)(device->registers + offset));
}

static void write_register(const struct serial_device *device, uint16_t offset,
                           uint8_t value) {
    if (device->mapping != 0) {
        aether_io_barrier();
        *(volatile uint8_t *)(device->registers + offset) = value;
        aether_io_barrier();
        return;
    }
    aether_io_write8((uint16_t)(device->registers + offset), value);
}

int serial_open(struct serial_device *device, aether_handle_t authority,
                const struct aether_device_info *info, size_t page) {
    if (info->kind != AETHER_DEVICE_NS16550)
        return AETHER_NOT_SUPPORTED;
    if (info->resource == AETHER_DEVICE_RESOURCE_MMIO) {
        if (page == 0 || (page & (page - 1)) != 0 || info->size < 8 ||
            page > SIZE_MAX / 2 || info->size > SIZE_MAX - 2 * page)
            return AETHER_INVALID;
        size_t prefix = info->address & (page - 1);
        size_t size = (prefix + (size_t)info->size + page - 1) & ~(page - 1);
        int64_t memory = aether_device_open(authority, info->index);
        if (memory < 0)
            return (int)memory;
        int64_t address = aether_map_any(0, (uint64_t)memory, 0, size,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (address < 0) {
            (void)aether_destroy_handle((uint64_t)memory);
            return (int)address;
        }
        *device =
            (struct serial_device){.memory = (uint64_t)memory,
                                   .mapping = (uintptr_t)address,
                                   .registers = (uintptr_t)address + prefix,
                                   .size = size};
        write_register(device, UART_INTERRUPT_ENABLE, 0);
        return AETHER_OK;
    }
    if (info->resource != AETHER_DEVICE_RESOURCE_IOPORT)
        return AETHER_NOT_SUPPORTED;
    if (info->address > UINT16_MAX || info->size < 8 ||
        info->size > UINT16_MAX - info->address + 1)
        return AETHER_INVALID;
    int64_t capability = aether_device_open(authority, info->index);
    if (capability < 0)
        return (int)capability;
    int result = aether_device_access((uint64_t)capability, true);
    if (result != AETHER_OK) {
        (void)aether_destroy_handle((uint64_t)capability);
        return result;
    }
    *device = (struct serial_device){.memory = (uint64_t)capability,
                                     .registers = info->address};
    write_register(device, UART_INTERRUPT_ENABLE, 0);
    write_register(device, UART_LINE_CONTROL, UART_LINE_DLAB);
    write_register(device, UART_DATA, 1);
    write_register(device, UART_INTERRUPT_ENABLE, 0);
    write_register(device, UART_LINE_CONTROL, 3);
    write_register(device, UART_FIFO_CONTROL, 0x07);
    write_register(device, UART_MODEM_CONTROL, 0x0b);
    return AETHER_OK;
}

void serial_close(struct serial_device *device) {
    if (device->mapping != 0)
        (void)aether_unmap(0, device->mapping, device->size);
    if (device->memory != 0) {
        if (device->mapping == 0)
            (void)aether_device_access(device->memory, false);
        (void)aether_destroy_handle(device->memory);
    }
    *device = (struct serial_device){0};
}

bool serial_read(struct serial_device *device, unsigned char *byte) {
    uint8_t status = read_register(device, UART_LINE_STATUS);
    if ((status & UART_LINE_DATA_READY) == 0)
        return false;
    uint8_t value = read_register(device, UART_DATA);
    if ((status & UART_LINE_ERROR) != 0)
        return false;
    *byte = value;
    return true;
}

bool serial_write(struct serial_device *device, unsigned char byte) {
    if ((read_register(device, UART_LINE_STATUS) & UART_LINE_TX_EMPTY) == 0)
        return false;
    write_register(device, UART_DATA, byte);
    return true;
}

bool serial_idle(struct serial_device *device) {
    return (read_register(device, UART_LINE_STATUS) &
            (UART_LINE_TX_EMPTY | UART_LINE_TX_IDLE)) ==
           (UART_LINE_TX_EMPTY | UART_LINE_TX_IDLE);
}
