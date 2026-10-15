/* Linux x86-64 omits padding before the epoll data union. */
#define __EPOLL_PACKED __attribute__((__packed__))
#include <bits/epoll-common.h>
