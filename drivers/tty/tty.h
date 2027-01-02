#ifndef TTY_DRIVER_H
#define TTY_DRIVER_H

#include <aether/device-server.h>
#include <aether/input.h>
#include <aether/tty.h>

struct buffer {
    uint8_t *data;
    size_t begin, end, allocated;
};

struct keyboard {
    uint8_t shift, control;
    bool caps;
};

struct terminal {
    struct buffer edit, input, output;
    uint32_t mode;
    uint32_t saved_mode;
    uint32_t owner;
    bool hidden;
    uint64_t focus;
    struct device_peer *watcher;
    uint32_t columns, rows;
};

extern struct terminal tty;
int tty_emit(const uint8_t *text, size_t length);
int tty_byte(uint8_t byte);
int tty_key(struct keyboard *keyboard,
            const struct aether_input_sample *sample);
void buffer_consume(struct buffer *buffer, size_t size);
void buffer_free(struct buffer *buffer);
int tty_pump(void);
int tty_discover(void);
#endif
