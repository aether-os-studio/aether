#ifndef POSIX_WIFI_H
#define POSIX_WIFI_H
#include <aether/ipc.h>
#include <stdbool.h>

/* inet.c holds its socket lock for these calls, including receive delivery. */
int64_t posix_wifi_register(uint64_t owner, aether_handle_t requests);
bool posix_wifi_observe(struct aether_queue_wait *);
bool posix_wifi_poll(void);
bool posix_wifi_phy(uint32_t index, uint32_t *phy);
void posix_wifi_close(uint64_t token);
int posix_wifi_request(uint64_t token, uint32_t port, uint32_t flags,
                       const void *bytes, size_t length, bool *handled);
int posix_inet_wifi_deliver(uint64_t token, uint32_t group, const void *bytes,
                            size_t length);
#endif
