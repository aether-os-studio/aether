#include <aether/io.h>

bool aether_io_ports_available(void) { return false; }

uint8_t aether_io_read8(uint16_t port) {
    (void)port;
    return UINT8_MAX;
}

uint16_t aether_io_read16(uint16_t port) {
    (void)port;
    return UINT16_MAX;
}

uint32_t aether_io_read32(uint16_t port) {
    (void)port;
    return UINT32_MAX;
}

void aether_io_write8(uint16_t port, uint8_t value) {
    (void)port;
    (void)value;
}

void aether_io_write16(uint16_t port, uint16_t value) {
    (void)port;
    (void)value;
}

void aether_io_write32(uint16_t port, uint32_t value) {
    (void)port;
    (void)value;
}

void aether_io_barrier(void) {
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}
