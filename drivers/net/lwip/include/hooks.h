#ifndef AETHER_LWIP_HOOKS_H
#define AETHER_LWIP_HOOKS_H
#include <lwip/ip_addr.h>
#include <stdbool.h>
struct tcp_pcb;
void aether_lwip_tcp_register(void *list, void *pcb);
void aether_lwip_tcp_remove(void *pcb);
bool aether_lwip_tcp_unlink(void *list, void *pcb);
int aether_lwip_tcp_port_used(uint16_t port);
bool aether_lwip_tcp_lookup(const ip_addr_t *local, uint16_t local_port,
                            const ip_addr_t *remote, uint16_t remote_port,
                            uint8_t netif, bool time_wait,
                            struct tcp_pcb **found);
uint32_t aether_lwip_isn(const ip_addr_t *local, uint16_t local_port,
                         const ip_addr_t *remote, uint16_t remote_port);
#endif
