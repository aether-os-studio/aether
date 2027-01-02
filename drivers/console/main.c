#include "serial.h"
#include <aether/boot.h>
#include <aether/ddi.h>
#include <aether/kmsg.h>
#include <aether/string.h>
#include <aether/device-server.h>
#include <aether/syscall.h>
#include <aether/tty.h>

static struct serial_device uart;
static uint64_t log_sequence;
static struct aether_kmsg log_message;
static size_t log_at;
static bool carriage_return;

/* Once the UART is ours, the kernel appends to its log only. Drain whole
 * records between output spans so that a prompt and a log line cannot race
 * at the character level. A slow device retains its position across polls. */
static bool drain_log(void) {
    if (log_at == log_message.length) {
        if (aether_kmsg_next(&log_sequence, &log_message))
            return true;
        log_at = 0;
    }
    while (log_at < log_message.length) {
        unsigned char byte = (unsigned char)log_message.text[log_at];
        if (byte == '\n' && !carriage_return) {
            if (!serial_write(&uart, '\r'))
                return false;
            carriage_return = true;
        }
        if (!serial_write(&uart, byte))
            return false;
        carriage_return = byte == '\r';
        ++log_at;
    }
    return true;
}

static int attach(struct device_peer *p, uint32_t key,
                  enum device_direction direction, size_t capacity) {
    (void)capacity;
    if (direction == DEVICE_WINDOW)
        return AETHER_DENIED;
    uint32_t feature = direction == DEVICE_FROM_DRIVER ? TTY_INPUT : TTY_OUTPUT;
    if (p->identity.uid)
        return AETHER_DENIED;
    return key == feature && (p->features & key) ? AETHER_OK : AETHER_DENIED;
}

static int open_uart(aether_handle_t parent) {
    for (uint64_t i = 0;; ++i) {
        struct aether_device_info info;
        int status = ddi_resource_at(i, &info);
        if (status)
            return status;
        status = serial_open(&uart, parent, &info);
        if (status != AETHER_NOT_SUPPORTED)
            return status;
    }
}

/* Backpressure is represented by the shared cursors. A full input lane
 * leaves the next byte in the UART. */
static void pump(struct device_lane *lane) {
    void *data;
    size_t bytes;
    if (device_span(lane, &data, &bytes))
        return;
    uint8_t *buffer = data;
    size_t used = 0;
    while (used < bytes) {
        bool ready = lane->producer ? serial_read(&uart, &buffer[used])
                                    : serial_write(&uart, buffer[used]);
        if (!ready)
            break;
        ++used;
    }
    if (used)
        (void)device_advance(lane, used);
}

int aether_main(const struct aether_bootstrap *boot) {
    static const struct device_ops ops = {.protocol = CONSOLE_PROTOCOL,
                                          .features = TTY_INPUT | TTY_OUTPUT,
                                          .attach = attach};
    int status = open_uart(boot->ddi);
    if (status)
        return status;
    int64_t since = ddi_console_claim(uart.memory);
    if (since < 0) {
        serial_close(&uart);
        return (int)since;
    }
    log_sequence = (uint64_t)since;
    struct device_server server;
    status =
        device_server_open(&server, boot->endpoint, "console/serial", &ops);
    while (!status) {
        status = device_server_poll(&server);
        if (status)
            break;
        bool output_idle = drain_log();
        for (struct device_peer *peer = server.peers; peer; peer = peer->next)
            for (struct device_lane *lane = peer->lanes; lane;
                 lane = lane->next)
                if (lane->producer || output_idle)
                    pump(lane);
        status = device_server_wait(
            &server,
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(500000));
    }
    serial_close(&uart);
    return status;
}
