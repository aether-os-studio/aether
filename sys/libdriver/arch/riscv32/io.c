#include <aether/io.h>

bool aether_io_ports_available(void) { return false; }

uint8_t aether_io_read8(uint16_t port) {
    (void)port;
    return UINT8_MAX;
}

void aether_io_write8(uint16_t port, uint8_t value) {
    (void)port;
    (void)value;
}

void aether_io_barrier(void) {
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}
