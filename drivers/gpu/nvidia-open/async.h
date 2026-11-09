#ifndef AETHER_NVIDIA_ASYNC_H
#define AETHER_NVIDIA_ASYNC_H

#include <nv.h>

NV_STATUS nvidia_work_init(void);
void nvidia_work_shutdown(void);
NV_STATUS nvidia_work_queue_create(struct os_work_queue **out);
void nvidia_work_queue_destroy(struct os_work_queue *queue);
NV_STATUS nvidia_work_submit(struct os_work_queue *queue,
                             void (*function)(void *), void *data);
NV_STATUS nvidia_timers_init(nv_state_t *control);
void nvidia_timers_shutdown(void);

#endif
