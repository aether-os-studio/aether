#ifndef POSIX_SOUNDCLIENT_H
#define POSIX_SOUNDCLIENT_H

#include <aether/ipc.h>
#include <stdbool.h>

int posix_soundclient_start(aether_handle_t bus, uint32_t page);
bool posix_soundclient_watching(void);
void posix_soundclient_observe(struct aether_queue_wait *wait);
bool posix_soundclient_poll(aether_handle_t bus, uint64_t now);
bool posix_soundclient_owns(uint64_t device);
int posix_soundclient_ioctl(uint64_t device, uint64_t description,
                            uint32_t status, uint64_t request, void *bytes,
                            size_t count, aether_handle_t memory,
                            size_t *actual);
int posix_soundclient_write(uint64_t device, uint64_t description,
                            uint32_t status, aether_handle_t memory,
                            uint64_t offset, size_t length, size_t *actual);
int posix_soundclient_read(uint64_t device, uint64_t description,
                           uint32_t status, aether_handle_t memory,
                           uint64_t offset, size_t length, size_t *actual);
void posix_soundclient_close(uint64_t description);
int posix_soundclient_ready(uint64_t device, uint64_t description,
                            uint32_t direction, int *ready);

#endif
