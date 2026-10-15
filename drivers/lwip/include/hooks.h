#ifndef AETHER_LWIP_HOOKS_H
#define AETHER_LWIP_HOOKS_H
#include <lwip/ip_addr.h>
uint32_t aether_lwip_isn(const ip_addr_t *local, uint16_t local_port,
                         const ip_addr_t *remote, uint16_t remote_port);
#endif
