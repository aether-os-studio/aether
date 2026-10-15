#ifndef AETHER_IO_H
#define AETHER_IO_H

#include <stdint.h>
#include <stdbool.h>

void aether_io_barrier(void);
/* Whether this backend can access a port I/O resource. */
bool aether_io_ports_available(void);
uint8_t aether_io_read8(uint16_t port);
void aether_io_write8(uint16_t port, uint8_t value);

#endif
