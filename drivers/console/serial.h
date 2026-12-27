#ifndef CONSOLE_SERIAL_H
#define CONSOLE_SERIAL_H

#include <aether/device.h>
#include <stdbool.h>

struct serial_device {
    aether_handle_t memory;
    uintptr_t mapping;
    size_t size;
    uintptr_t registers;
    unsigned int register_shift;
    bool registers32;
    bool pl011;
};

int serial_open(struct serial_device *device, aether_handle_t authority,
                const struct aether_device_info *info, size_t page);
void serial_close(struct serial_device *device);
bool serial_read(struct serial_device *device, unsigned char *byte);
bool serial_write(struct serial_device *device, unsigned char byte);
bool serial_idle(struct serial_device *device);

/* The ARM PrimeCell UART, which the serial_* calls hand over to. */
int pl011_open(struct serial_device *device, aether_handle_t authority,
               const struct aether_device_info *info, size_t page);
bool pl011_read(struct serial_device *device, unsigned char *byte);
bool pl011_write(struct serial_device *device, unsigned char byte);
bool pl011_idle(struct serial_device *device);

#endif
