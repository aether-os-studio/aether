#pragma once
#include <stdint.h>
#include <sys/types.h>
#include <netinet/in.h>

typedef unsigned char u_char;
typedef unsigned short u_short;
typedef unsigned int u_int;
typedef unsigned long u_long;
typedef struct {
    uint16_t id, flags, qdcount, ancount, nscount, arcount;
} HEADER;
struct __res_state {
    int unused;
};

#define C_IN 1
#define T_A 1
#define T_NS 2
#define T_CNAME 5
#define T_SOA 6
#define T_PTR 12
#define T_MX 15
#define T_TXT 16
#define T_AAAA 28
#define T_SRV 33
#define T_SVCB 64
#define T_HTTPS 65
#define ns_t_mx T_MX
#define ns_t_txt T_TXT
#define ns_t_soa T_SOA
#define ns_t_ns T_NS
#define ns_t_srv T_SRV
#define _PATH_RESCONF "/etc/resolv.conf"
#define HOST_NOT_FOUND 1
#define TRY_AGAIN 2
#define NO_RECOVERY 3
#define NO_DATA 4
#define NS_INT16SZ 2
#define NS_INT32SZ 4
#define GETSHORT(value, cursor)                                                \
    do {                                                                       \
        (value) = (unsigned short)((cursor)[0] << 8 | (cursor)[1]);            \
        (cursor) += 2;                                                         \
    } while (0)
#define GETLONG(value, cursor)                                                 \
    do {                                                                       \
        (value) = (uint32_t)((cursor)[0] << 24 | (cursor)[1] << 16 |           \
                             (cursor)[2] << 8 | (cursor)[3]);                  \
        (cursor) += 4;                                                         \
    } while (0)

int dn_expand(const unsigned char *, const unsigned char *,
              const unsigned char *, char *, int);
int res_query(const char *, int, int, unsigned char *, int);
