#pragma once
#include <sys/socket.h>
#include <stdint.h>

typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;
struct in_addr {
    in_addr_t s_addr;
};
struct in6_addr {
    uint8_t s6_addr[16];
};
extern const struct in6_addr in6addr_any;
extern const struct in6_addr in6addr_loopback;
struct ip_mreq {
    struct in_addr imr_multiaddr, imr_interface;
};
struct ip_mreqn {
    struct in_addr imr_multiaddr, imr_address;
    int imr_ifindex;
};
struct ipv6_mreq {
    struct in6_addr ipv6mr_multiaddr;
    unsigned int ipv6mr_interface;
};
struct sockaddr_in {
    sa_family_t sin_family;
    in_port_t sin_port;
    struct in_addr sin_addr;
    unsigned char sin_zero[8];
};
struct sockaddr_in6 {
    sa_family_t sin6_family;
    in_port_t sin6_port;
    uint32_t sin6_flowinfo;
    struct in6_addr sin6_addr;
    uint32_t sin6_scope_id;
};

#define INADDR_ANY UINT32_C(0x00000000)
#define INADDR_BROADCAST UINT32_C(0xffffffff)
#define INADDR_LOOPBACK UINT32_C(0x7f000001)
#define INADDR_NONE UINT32_C(0xffffffff)
#define IN6ADDR_ANY_INIT                                                       \
    {                                                                          \
        {{0}}                                                                  \
    }
#define IN6ADDR_LOOPBACK_INIT                                                  \
    {                                                                          \
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}}                     \
    }
#define INET_ADDRSTRLEN 16
#define INET6_ADDRSTRLEN 46
#define IP_TOS 1
#define IP_TTL 2
#define IP_MULTICAST_IF 32
#define IP_MULTICAST_TTL 33
#define IP_MULTICAST_LOOP 34
#define IP_MULTICAST_ALL 49
#define IP_ADD_MEMBERSHIP 35
#define IP_DROP_MEMBERSHIP 36
#define IPV6_V6ONLY 26
#define IPV6_MULTICAST_HOPS 18
#define IPV6_JOIN_GROUP 20
#define IPV6_LEAVE_GROUP 21
#define IPV6_UNICAST_HOPS 16
#define IPV6_MULTICAST_LOOP 19
#define IPV6_MULTICAST_IF 17
#define IN6_IS_ADDR_V4MAPPED(address)                                          \
    (!(address)->s6_addr[0] && !(address)->s6_addr[1] &&                       \
     !(address)->s6_addr[2] && !(address)->s6_addr[3] &&                       \
     !(address)->s6_addr[4] && !(address)->s6_addr[5] &&                       \
     (address)->s6_addr[10] == 0xff && (address)->s6_addr[11] == 0xff)
#define IN6_IS_ADDR_MC_NODELOCAL(address)                                      \
    ((address)->s6_addr[0] == 0xff && ((address)->s6_addr[1] & 15) == 1)
#define IN6_IS_ADDR_MC_ORGLOCAL(address)                                       \
    ((address)->s6_addr[0] == 0xff && ((address)->s6_addr[1] & 15) == 8)
#define IN6_IS_ADDR_MC_SITELOCAL(address)                                      \
    ((address)->s6_addr[0] == 0xff && ((address)->s6_addr[1] & 15) == 5)
#define IN6_IS_ADDR_UNSPECIFIED(address)                                       \
    (!(address)->s6_addr[0] && !(address)->s6_addr[1] &&                       \
     !(address)->s6_addr[2] && !(address)->s6_addr[3] &&                       \
     !(address)->s6_addr[4] && !(address)->s6_addr[5] &&                       \
     !(address)->s6_addr[6] && !(address)->s6_addr[7] &&                       \
     !(address)->s6_addr[8] && !(address)->s6_addr[9] &&                       \
     !(address)->s6_addr[10] && !(address)->s6_addr[11] &&                     \
     !(address)->s6_addr[12] && !(address)->s6_addr[13] &&                     \
     !(address)->s6_addr[14] && !(address)->s6_addr[15])
#define IN6_IS_ADDR_LOOPBACK(address)                                          \
    (!(address)->s6_addr[0] && !(address)->s6_addr[1] &&                       \
     !(address)->s6_addr[2] && !(address)->s6_addr[3] &&                       \
     !(address)->s6_addr[4] && !(address)->s6_addr[5] &&                       \
     !(address)->s6_addr[6] && !(address)->s6_addr[7] &&                       \
     !(address)->s6_addr[8] && !(address)->s6_addr[9] &&                       \
     !(address)->s6_addr[10] && !(address)->s6_addr[11] &&                     \
     !(address)->s6_addr[12] && !(address)->s6_addr[13] &&                     \
     !(address)->s6_addr[14] && (address)->s6_addr[15] == 1)
#define IN6_IS_ADDR_LINKLOCAL(address)                                         \
    ((address)->s6_addr[0] == 0xfe && ((address)->s6_addr[1] & 0xc0) == 0x80)
#define IN6_IS_ADDR_SITELOCAL(address)                                         \
    ((address)->s6_addr[0] == 0xfe && ((address)->s6_addr[1] & 0xc0) == 0xc0)
#define IN6_IS_ADDR_MULTICAST(address) ((address)->s6_addr[0] == 0xff)
#define IN6_IS_ADDR_MC_GLOBAL(address) IN6_IS_ADDR_MULTICAST(address)
#define IN6_IS_ADDR_MC_LINKLOCAL(address) IN6_IS_ADDR_MC_NODELOCAL(address)
#define IN_MULTICAST(address)                                                  \
    (((address) & UINT32_C(0xf0000000)) == UINT32_C(0xe0000000))

uint16_t htons(uint16_t);
uint16_t ntohs(uint16_t);
uint32_t htonl(uint32_t);
uint32_t ntohl(uint32_t);
