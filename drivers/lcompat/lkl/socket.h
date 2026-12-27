#ifndef AETHER_LKL_SOCKET_H
#define AETHER_LKL_SOCKET_H

#include <asm/socket.h>

/* Socket arguments sent to the Linux kernel inside LKL. */
#define LKL_AF_INET 2
#define LKL_AF_NETLINK 16
#define LKL_AF_PACKET 17
#define LKL_SOCK_DGRAM 2
#define LKL_SOCK_RAW 3
#define LKL_SOCK_NONBLOCK 04000
#define LKL_SOL_NETLINK 270
#define LKL_SOL_PACKET 263
#define LKL_MSG_PEEK 2

#endif
