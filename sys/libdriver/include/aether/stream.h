#ifndef AETHER_STREAM_H
#define AETHER_STREAM_H

#include <aether/ipc.h>

#define AETHER_STREAM_VERSION 0x53540001U
#define AETHER_STREAM_READABLE 1U
#define AETHER_STREAM_WRITABLE 2U
#define AETHER_STREAM_NONBLOCK 4U
#define AETHER_STREAM_CONTROLLABLE 8U
#define AETHER_STREAM_MAX_TRANSFER 65536U

enum aether_stream_operation {
    AETHER_STREAM_CONNECT = 1,
    AETHER_STREAM_READ,
    AETHER_STREAM_WRITE,
    AETHER_STREAM_CLOSE,
    AETHER_STREAM_CONTROL,
    AETHER_STREAM_CANCEL
};

struct aether_stream_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t flags;
    uint64_t length;
    uint64_t reserved[5];
};

int aether_stream_connect(aether_handle_t endpoint, aether_handle_t reply,
                          uint32_t protocol, uint32_t access, uint64_t cookie);
int aether_stream_request(aether_handle_t session, uint32_t protocol,
                          uint32_t operation, aether_handle_t memory,
                          uint64_t offset, uint32_t length, uint32_t flags,
                          uint64_t cookie);
int aether_stream_decode(const struct aether_completion *completion,
                         uint32_t protocol,
                         struct aether_stream_control *control);

#endif
