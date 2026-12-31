#pragma once
#include <poll.h>

/* A watch is itself readable when any member is ready. The kernel receives
 * all underlying queues and futex words in one wait, including nested loops. */
struct port_event {
    int fd;
    short events;
    void *data;
};
int port_watch_create(void);
int port_watch_add(int watch, int fd, short events, void *data);
int port_watch_change(int watch, int fd, short events, void *data);
int port_watch_remove(int watch, int fd);
typedef void (*port_watch_record_t)(void *out, size_t index,
                                    const struct port_event *ready);
int port_watch_wait(int watch, port_watch_record_t record, void *out,
                    size_t capacity, const struct timespec *timeout);
int port_signal_open(int number);
int port_signal_read(int fd, int *number);
