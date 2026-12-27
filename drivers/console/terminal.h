#ifndef CONSOLE_TERMINAL_H
#define CONSOLE_TERMINAL_H

#include "serial.h"
#include <aether/terminal.h>

void terminal_init(void);
struct terminal_peer {
    uint64_t epoch;
    uint32_t session;
    uint32_t group;
    uint32_t foreground;
    uint32_t access;
    uint32_t flags;
};

int terminal_bind(const struct aether_terminal_route *route, size_t length,
                  aether_handle_t channel);
void terminal_unbind(const struct aether_terminal_route *route);
int terminal_access_snapshot(uint64_t program, uint32_t *slot,
                             struct terminal_peer *peer);
bool terminal_access_request(const struct aether_terminal_event *event);
bool terminal_tostop(void);
void terminal_poll(struct serial_device *serial);
void terminal_input_route(struct serial_device *serial, uint64_t epoch);
size_t terminal_write(const unsigned char *bytes, size_t length);
size_t terminal_read(unsigned char *bytes, size_t length, bool *complete);
bool terminal_canonical(void);
uint8_t terminal_minimum(void);
uint64_t terminal_timeout(void);
int terminal_control(struct aether_terminal *request,
                     struct serial_device *serial);

#endif
