#ifndef AETHER_LWIPOPTS_H
#define AETHER_LWIPOPTS_H

/* The service owns the stack on one event-loop thread. */
#define NO_SYS 1
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_SOCKET 0
#define LWIP_NETCONN 0
#define MEM_ALIGNMENT 16
#define MEM_CUSTOM_ALLOCATOR 1
#define MEMP_MEM_MALLOC 1
#define LWIP_STATS 0
#define LWIP_IPV4 1
#define LWIP_IPV6 1
#define LWIP_IPV6_AUTOCONFIG 1
#define LWIP_IPV6_MLD 1
#define LWIP_IPV6_DHCP6 1
#define LWIP_IPV6_DHCP6_STATELESS 1
#define LWIP_DHCP 1
#define LWIP_DHCP_DOES_ACD_CHECK 1
#define LWIP_AUTOIP 1
#define LWIP_DHCP_AUTOIP_COOP 1
#define LWIP_DNS 1
#define LWIP_IGMP 1
#define LWIP_TCP 1
#define LWIP_UDP 1
#define LWIP_RAW 1
#define LWIP_NETIF_LOOPBACK 1
#define LWIP_HAVE_LOOPIF 1
#define LWIP_LOOPBACK_MAX_PBUFS 256
#define LWIP_NETIF_STATUS_CALLBACK 1
#define LWIP_NETIF_LINK_CALLBACK 1
#define LWIP_NETIF_EXT_STATUS_CALLBACK 1
#define LWIP_NETIF_HOSTNAME 1
#define LWIP_SO_RCVTIMEO 1
#define LWIP_TCP_KEEPALIVE 1
#define LWIP_TCP_SACK_OUT 1
#define LWIP_WND_SCALE 1
#define TCP_RCV_SCALE 4
#define TCP_WND (65535U << TCP_RCV_SCALE)
#define TCP_SND_BUF (1024U * 1024U)
#define TCP_SNDLOWAT (2U * TCP_MSS + 1U)
#define TCP_SND_QUEUELEN ((4U * TCP_SND_BUF + TCP_MSS - 1U) / TCP_MSS)
#define TCP_MSS 1460
#define TCP_QUEUE_OOSEQ 1
#define TCP_OOSEQ_MAX_BYTES (256U * 1024U)
#define TCP_OOSEQ_MAX_PBUFS 256
#define LWIP_TCP_TIMESTAMPS 1
#define TCP_LISTEN_BACKLOG 1
#define LWIP_CHECKSUM_ON_COPY 1
#define IP_REASSEMBLY 1
#define IP_FRAG 1
#define IP_REASS_MAX_PBUFS 256
#define LWIP_IPV6_REASS 1
#define IPV6_FRAG_COPYHEADER 1
#define LWIP_TCP_PCB_NUM_EXT_ARGS 1
#define LWIP_IPV6_FRAG 1
#define ARP_QUEUEING 1
#define ARP_QUEUE_LEN 16
#define SO_REUSE 1
#define LWIP_HOOK_FILENAME "hooks.h"
#define LWIP_HOOK_TCP_PCB_REGISTER(list, pcb)                                  \
    aether_lwip_tcp_register(list, pcb)
#define LWIP_HOOK_TCP_PCB_FREE(pcb) aether_lwip_tcp_remove(pcb)
#define LWIP_HOOK_TCP_PCB_UNLINK(list, pcb) aether_lwip_tcp_unlink(list, pcb)
#define LWIP_HOOK_TCP_PORT_USED(port) aether_lwip_tcp_port_used(port)
#define LWIP_HOOK_TCP_PCB_LOOKUP aether_lwip_tcp_lookup
#define LWIP_HOOK_TCP_ISN(local, lport, remote, rport)                         \
    aether_lwip_isn(local, lport, remote, rport)

#endif
