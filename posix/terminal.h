#ifndef POSIX_TERMINAL_H
#define POSIX_TERMINAL_H

#include "state.h"
#include <aether/terminal.h>

struct posix_terminal {
    struct posix_terminal *backend;
    _Atomic uint32_t session;
    _Atomic uint32_t foreground;
    struct posix_terminal *routed;
    struct aether_terminal_route *view;
    aether_handle_t memory;
    aether_handle_t reply;
    aether_handle_t channel;
    uint64_t tag;
    uint32_t connecting;
    int error;
};

static inline struct posix_terminal *
posix_terminal_backend(struct posix_terminal *terminal) {
    return terminal->backend != NULL ? terminal->backend : terminal;
}

int posix_terminal_init(uint32_t page_size, aether_handle_t management);
int posix_terminal_connect(struct posix_terminal *terminal,
                           const char *service);
void posix_terminal_observe(struct aether_queue_wait *wait);
bool posix_terminal_poll(void);
void posix_terminal_publish(struct posix_terminal *terminal);
void posix_terminal_changed(struct posix_process *process);
void posix_terminal_flush(void);

void posix_terminal_open(struct posix_process *process,
                         struct posix_terminal *terminal, bool noctty);
void posix_terminal_exit(struct posix_process *process);
int posix_terminal_request(struct posix_process *process,
                           struct aether_posix_control *control);

#endif
