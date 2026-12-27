#include <aether/syscall.h>
#include <aether/io.h>
#include "serial.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned char registers[4096] __attribute__((aligned(4096)));

void aether_io_barrier(void) {}
uint8_t aether_io_read8(uint16_t port) {
    (void)port;
    assert(false);
    return 0;
}
void aether_io_write8(uint16_t port, uint8_t value) {
    (void)port;
    (void)value;
    assert(false);
}
int64_t aether_device_open(aether_handle_t authority, uint32_t index) {
    (void)authority;
    (void)index;
    return 1;
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, uint64_t size, uint32_t protections) {
    (void)space;
    (void)memory;
    (void)offset;
    (void)size;
    (void)protections;
    return (int64_t)(uintptr_t)registers;
}
int aether_unmap(aether_handle_t space, uint64_t address, uint64_t size) {
    (void)space;
    (void)address;
    (void)size;
    return AETHER_OK;
}
int aether_destroy_handle(aether_handle_t handle) {
    (void)handle;
    return AETHER_OK;
}
int aether_device_access(aether_handle_t device, bool enable) {
    (void)device;
    (void)enable;
    return AETHER_OK;
}

int main(void) {
    for (unsigned int wide = 0; wide < 2; ++wide) {
        memset(registers, 0xa5, sizeof(registers));
        unsigned int shift = wide ? 2U : 0U;
        struct aether_device_info info = {
            .kind = AETHER_DEVICE_NS16550,
            .resource = AETHER_DEVICE_RESOURCE_MMIO,
            .address = 0x2500400,
            .size = 0x400,
            .flags = wide ? AETHER_DEVICE_SERIAL_WIDTH32 |
                                (shift << AETHER_DEVICE_SERIAL_SHIFT_BITS)
                          : 0};
        struct serial_device device;
        assert(serial_open(&device, 1, &info, 4096) == AETHER_OK);
        unsigned char *uart = registers + (info.address & 4095U);
        assert(device.registers == (uintptr_t)uart);
        assert(uart[1U << shift] == 0);
        assert((uart[3U << shift] & 0x80U) == 0);
        if (wide)
            assert(uart[(1U << shift) + 1] == 0);
        uart[5U << shift] = 0x60;
        assert(serial_write(&device, 'A'));
        assert(uart[0] == 'A');
        if (wide)
            assert(uart[1] == 0 && uart[2] == 0 && uart[3] == 0);
        assert(serial_idle(&device));
        uart[5U << shift] = 1;
        uart[0] = 'B';
        unsigned char byte = 0;
        assert(serial_read(&device, &byte) && byte == 'B');
        uart[5U << shift] = 0;
        assert(!serial_read(&device, &byte));
        serial_close(&device);
    }
    puts(
        "SERIAL TEST PASS: byte and 32-bit shifted MMIO, receive and transmit");
    return 0;
}
