#ifndef AETHER_MEDIA_THREAD_H
#define AETHER_MEDIA_THREAD_H

#include <stddef.h>
struct media_thread;
int media_thread_start(struct media_thread **result, size_t stack_size,
                       int (*function)(void *), void *argument);
int media_thread_join(struct media_thread *thread, int *result);
#endif
