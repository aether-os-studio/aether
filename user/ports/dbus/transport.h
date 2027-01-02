#pragma once
#include <aether/libdevice.h>

struct bus_stream {
    struct device_port port;
    aether_handle_t remote, process, memory;
    uint64_t program, sent, received;
    struct aether_identity identity;
    size_t offset, length;
    unsigned char bytes[AETHER_IPC_CONTROL_SIZE];
    uint64_t retry_at;
    int read_error;
    bool await_process, eof;
};

int bus_stream_listen(struct bus_stream *stream, const char *name);
int bus_stream_connect(struct bus_stream *stream, const char *name);
int bus_stream_accept(struct bus_stream *listener, struct bus_stream *stream);
int bus_stream_pair(struct bus_stream *first, struct bus_stream *second);
void bus_stream_close(struct bus_stream *stream);
int64_t bus_stream_read(struct bus_stream *stream, void *data, size_t bytes);
int64_t bus_stream_write(struct bus_stream *stream, const void *first,
                         size_t first_size, const void *second,
                         size_t second_size);
bool bus_stream_readable(struct bus_stream *stream);
bool bus_stream_closed(struct bus_stream *stream);
