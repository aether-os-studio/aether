#ifndef NETSERVER_WIFI_H
#define NETSERVER_WIFI_H
#include <aether/ipc.h>
#include <stdbool.h>

struct net_service;
struct nlmsghdr;

int64_t net_wifi_start(void);
struct aether_queue_wait net_wifi_observe(void);
bool net_wifi_poll(struct net_service *service);
void net_wifi_reset(void);
void net_wifi_snapshot(struct net_service *service);
int64_t net_wifi_register(uint64_t owner, aether_handle_t requests);
void net_wifi_close(uint64_t token);
int net_wifi_request(uint64_t token, uint32_t port, uint32_t flags,
                     struct nlmsghdr *request);
const struct nlmsghdr *net_wifi_family(void);
int net_wifi_event(struct net_service *service, uint32_t operation,
                   uint64_t token, uint32_t value, uint32_t flags,
                   const void *bytes, size_t length);
#endif
