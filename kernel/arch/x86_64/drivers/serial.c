#include <arch/io.h>
#include <arch/platform.h>

#define UART_DATA 0
#define UART_INTERRUPT 1
#define UART_FIFO 2
#define UART_LINE_CONTROL 3
#define UART_MODEM_CONTROL 4
#define UART_LINE_STATUS 5
#define UART_TX_EMPTY (1U << 5)
#define UART_POLL_LIMIT 1000000U

static uint16_t uart_port;

bool arch_console_init(const struct boot_info *info) {
    const struct boot_device *device =
        boot_device_find(info, BOOT_DEVICE_SERIAL);
    if (device == NULL || device->resource_count == 0 ||
        device->resources[0].type != BOOT_RESOURCE_IOPORT ||
        device->resources[0].base > UINT16_MAX - 8 ||
        device->resources[0].size < 8)
        return false;
    uart_port = (uint16_t)device->resources[0].base;
    io_write8(uart_port + UART_INTERRUPT, 0);
    io_write8(uart_port + UART_LINE_CONTROL, 0x80);
    io_write8(uart_port + UART_DATA, 1);
    io_write8(uart_port + UART_INTERRUPT, 0);
    io_write8(uart_port + UART_LINE_CONTROL, 3);
    io_write8(uart_port + UART_FIFO, 0xc7);
    io_write8(uart_port + UART_MODEM_CONTROL, 3);
    return true;
}

void arch_console_putc(char character) {
    if (uart_port == 0)
        return;
    if (character == '\n')
        arch_console_putc('\r');
    for (unsigned int retry = 0; retry < UART_POLL_LIMIT; ++retry) {
        if ((io_read8(uart_port + UART_LINE_STATUS) & UART_TX_EMPTY) != 0) {
            io_write8(uart_port + UART_DATA, (uint8_t)character);
            return;
        }
        arch_relax();
    }
}
