#ifndef AETHER_CDEV_SERVER_H
#define AETHER_CDEV_SERVER_H

#include <aether/cdev.h>
#include <stdbool.h>
#include <stddef.h>

/* A driver's end of `aether/cdev.h`: one thread per open file, so a handler
 * may block, and may reach back into the caller's memory while it runs. */

struct cdev_server;
struct cdev_file;

/* One range of an mmap: a memory object the client maps, and where. */
struct cdev_range {
    aether_handle_t memory;
    uint64_t offset;
    uint64_t length;
    /* Whether the server keeps its handle; otherwise it is sent and closed. */
    bool borrowed;
};

struct cdev_mapping {
    struct cdev_range *ranges;
    size_t count;
};

struct cdev_ops {
    /* Fill the nodes to publish; the array is the server's to free. */
    int (*nodes)(void *context, struct aether_cdev_node **nodes, size_t *count);
    int (*open)(void *context, struct cdev_file *file, uint32_t minor,
                uint32_t flags, void **private);
    /* The argument is a copy in the window; return >= 0 or -errno. */
    int64_t (*ioctl)(void *private, struct cdev_file *file, uint64_t request,
                     void *argument, size_t size);
    int (*mmap)(void *private, struct cdev_file *file, uint64_t offset,
                uint64_t length, uint32_t protections,
                struct cdev_mapping *mapping);
    /* Copy at most `size` bytes of pending data; 0 when there is none. */
    int64_t (*read)(void *private, struct cdev_file *file, void *buffer,
                    size_t size);
    void (*close)(void *private, struct cdev_file *file);
};

int cdev_server_start(struct cdev_server **out, aether_handle_t bus,
                      uint32_t major, const struct cdev_ops *ops,
                      void *context);

/* Callbacks into the client of the request this thread is serving. Each
 * answers AETHER_OK or a negative error; out of a request they fail. */
int cdev_copy_in(void *destination, uint64_t source, size_t length);
int cdev_copy_out(uint64_t destination, const void *source, size_t length);
/* The calling client's fd, if it names a file of this server. */
struct cdev_file *cdev_file_from_fd(int fd);
/* The same for a file of this process's server of another major. */
struct cdev_file *cdev_file_from_fd_of(int fd, uint32_t major);
void cdev_file_put(struct cdev_file *file);
/* Memory behind a dma-buf fd of the client, and a new one for memory. */
int cdev_fd_memory(int fd, aether_handle_t *memory, uint64_t *size);
int cdev_fd_export(aether_handle_t memory, uint64_t size, uint32_t flags,
                   int *fd);

/* The file and program a thread is serving, or NULL/0 outside a request. */
struct cdev_file *cdev_current_file(void);
uint64_t cdev_current_program(void);
/* True while this thread runs a request on behalf of a client. */
bool cdev_in_request(void);

void *cdev_file_private(const struct cdev_file *file);
uint32_t cdev_file_minor(const struct cdev_file *file);
uint64_t cdev_file_program(const struct cdev_file *file);
/* Change the readiness bits the client's poll sees, and wake it. */
void cdev_file_ready(struct cdev_file *file, uint32_t set, uint32_t clear);
bool cdev_file_get(struct cdev_file *file);

#endif
