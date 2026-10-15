#ifndef AETHER_CONSOLE_H
#define AETHER_CONSOLE_H

#include <aether/ipc.h>

#define AETHER_CONSOLE_VERSION 0x434f0001U
#define AETHER_CONSOLE_READABLE 1U
#define AETHER_CONSOLE_WRITABLE 2U
#define AETHER_CONSOLE_NONBLOCK 4U
#define AETHER_CONSOLE_CONTROLLABLE 8U
#define AETHER_CONSOLE_MAX_TRANSFER 65536U

enum aether_console_operation {
    AETHER_CONSOLE_CONNECT = 1,
    AETHER_CONSOLE_READ,
    AETHER_CONSOLE_WRITE,
    AETHER_CONSOLE_CLOSE,
    AETHER_CONSOLE_TERMINAL,
    AETHER_CONSOLE_CANCEL,
    AETHER_CONSOLE_BIND_TERMINAL
};

struct aether_console_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t flags;
    uint64_t length;
    uint64_t reserved[5];
};

int aether_console_connect(aether_handle_t endpoint, aether_handle_t reply,
                           uint32_t access, uint64_t cookie);
int aether_console_request(aether_handle_t session, uint32_t operation,
                           aether_handle_t memory, uint64_t offset,
                           uint32_t length, uint32_t flags, uint64_t cookie);
int aether_console_decode(const struct aether_completion *completion,
                          struct aether_console_control *control);

#endif
