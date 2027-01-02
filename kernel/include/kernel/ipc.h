#ifndef KERNEL_IPC_H
#define KERNEL_IPC_H

#include <kernel/address_space.h>
#include <kernel/handle.h>
#include <aether/ipc.h>

struct queue;
struct channel;
struct wait_source;

struct ipc_sender {
    uint64_t thread;
    uint64_t program;
    uint32_t cpu;
    struct aether_identity identity;
};

struct queue *queue_create(uint32_t capacity);
struct resource *queue_resource(struct queue *queue);
struct wait_source *queue_wait_source(struct queue *queue);
uint32_t queue_producer_cpu(struct queue *queue);
uint64_t queue_sequence(struct queue *queue);
bool queue_pending(struct queue *queue);
int queue_watch(struct queue *target, struct queue *watcher, uint64_t tag);
int queue_unwatch(struct queue *target, struct queue *watcher);
int queue_map(struct queue *queue, struct address_space *space, uint64_t hint,
              bool fixed, uint64_t *address);
int64_t queue_claim(struct queue *queue, uint64_t sequence,
                    struct handle_space *handles);
struct channel *channel_create(struct queue *queue);
struct channel *channel_create_tagged(struct queue *queue, uint64_t tag);
struct resource *channel_resource(struct channel *channel);
int channel_status(struct channel *channel);
void channel_close(struct channel *channel);
int64_t channel_map(struct channel *channel, struct address_space *space,
                    const struct ipc_sender *sender);
int channel_notify(struct channel *channel);
int channel_send(struct channel *channel, struct handle_space *handles,
                 const struct aether_message *message,
                 const struct ipc_sender *sender);
/* A message with no program behind it, for the kernel's own asks -- a paged
 * object's demand for a page is the one there is. */
int channel_send_kernel(struct channel *channel, uint64_t cookie,
                        uint64_t offset, uint64_t length);

#endif
