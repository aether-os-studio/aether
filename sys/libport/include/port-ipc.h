#pragma once
#include <aether/libdevice.h>
#include <sys/types.h>
#include <sys/uio.h>

/* Descriptors are local names. Only the underlying capability crosses IPC. */
int port_memory_create(size_t size);
enum port_memory_type {
    PORT_MEMORY_READ_ONLY,
    PORT_MEMORY_WRITABLE,
    /* Linear display memory. Synchronize with the producer before CPU reads. */
    PORT_MEMORY_IMAGE
};
int port_memory_import(aether_handle_t handle, size_t length,
                       enum port_memory_type type);
/* Borrow a display memory capability for the lifetime of a descriptor. */
aether_handle_t port_image_memory(int fd, size_t *length);

/* Borrow a device queue for the lifetime of a pollable descriptor. */
int port_lane_open(struct device_lane *lane);
int port_queue_open(aether_handle_t queue,
                    const struct aether_queue_header *mapping);

/* Start a helper with fresh descriptors, returning its owned thread handle. */
int port_spawn(const char *path, char *const *args, char *const *env,
               aether_handle_t *child);
/* Names are relative to the AMBUS session namespace. */
int port_listen(const char *name);
int port_accept(int listener);
int port_connect(const char *name);
int port_pair(int ends[2]);
uint64_t port_peer(int fd);

/* One ordered packet per send. A packet carries bytes, a memory or counter
 * descriptor or both. Receive transfers ownership of the returned descriptor.
 */
struct port_packet {
    int fd;
    size_t size;
    uint8_t data[AETHER_IPC_CONTROL_SIZE];
};
ssize_t port_send(int fd, const void *data, size_t size, int memory);
int port_receive(int fd, struct port_packet *packet);

/* Byte streams retain unread bytes. A zero-byte port_send with a descriptor
 * before a request queues that capability for the reader, in stream order. */
ssize_t port_stream_read(int fd, void *data, size_t size);
ssize_t port_stream_writev(int fd, const struct iovec *iov, int count);
int port_stream_take_fd(int fd);

/* A pollable counter lives entirely in one shared memory capability. */
int port_event_create(bool semaphore, bool nonblock);
int port_timer_create(int clock);
struct itimerspec;
int port_timer_set(int fd, bool absolute, const struct itimerspec *value,
                   struct itimerspec *old);
int port_timer_get(int fd, struct itimerspec *value);
