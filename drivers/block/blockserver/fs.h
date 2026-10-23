#ifndef AETHER_BLOCKSERVER_FS_H
#define AETHER_BLOCKSERVER_FS_H

#include "device.h"
#include <aether/ipc.h>

int blockserver_fs_attach(struct block_device *block, aether_handle_t bus,
                          unsigned int index, uint32_t page_size);
int blockserver_fs_poll(void);
void blockserver_fs_detach(struct block_device *block);

/* The queues this layer is woken by, written into a wait set the caller is
 * building: the queue each filesystem is registered on and the queue each
 * session is served on. */
size_t blockserver_fs_waits(struct aether_queue_wait *waits, size_t limit);

/* Whether a queue is one of this layer's, which is what a wait set built before
 * a pass is checked against after it: a pass can end a session, and waiting on
 * a queue that is gone is waiting for a message that can never come. */
bool blockserver_fs_listens(aether_handle_t queue);

#endif
