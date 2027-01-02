#ifndef AETHER_STREAM_H
#define AETHER_STREAM_H

#include <aether/lock.h>
#include <aether/tty.h>

struct aether_stream_state {
    struct ulock lock;
    uint64_t offset;
    _Atomic uint32_t read_closed, write_closed, changed;
    size_t head, used;
    unsigned char bytes[];
};

struct aether_pty_queue {
    size_t head, length, ready;
};

/* Queue offsets are relative to the shared mapping. */
struct aether_pty {
    struct ulock lock;
    _Atomic uint32_t master_closed, slave_closed, changed;
    struct tty_events events;
    struct {
        uint32_t input, output, control, local;
        uint8_t character[8];
    } mode;
    uint16_t size[4];
    bool stopped, resized;
    struct aether_pty_queue input, output;
    uint16_t data[];
};

#define AETHER_PTY_OPOST 1U
#define AETHER_PTY_ONLCR 2U
#define AETHER_PTY_ECHO 1U
#define AETHER_PTY_EOF (1U << 8)

/* Caller holds the PTY lock and publishes the queue change after unlocking. */
bool aether_pty_put(struct aether_pty *pty, size_t mapped, unsigned char byte);

struct aether_futex_wait;
/* A step returns the transferred byte count or a negative Aether status.
 * AETHER_BUSY arms two words that the caller may wait on before retrying. */
int64_t aether_pty_write(struct aether_pty *pty, size_t mapped,
                         const void *buffer, size_t length,
                         struct aether_futex_wait words[2]);
int64_t aether_pipe_transfer(struct aether_stream_state *state, size_t mapped,
                             void *buffer, size_t length, bool writing,
                             struct aether_futex_wait words[2]);

int64_t aether_tree_transfer(struct device_session *tree, uint64_t inode,
                             aether_handle_t data, uint64_t *position,
                             void **view, size_t *mapped, void *buffer,
                             size_t length, bool writing, bool append,
                             bool writable);
#endif
