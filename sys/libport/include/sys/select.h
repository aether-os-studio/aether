#pragma once

#include <sys/types.h>
#include <sys/time.h>

/* Aether exposes readiness through poll.  fd_set remains an opaque handle
 * for source compatibility with interfaces such as curl_multi_fdset. */
typedef struct fd_set {
    unsigned long __aether_opaque;
} fd_set;

#define FD_SETSIZE ((int)(((unsigned int)-1) >> 1))

#define FD_ZERO(set) ((set)->__aether_opaque = 0)
#define FD_SET(fd, set) ((void)(fd), (void)(set))
#define FD_CLR(fd, set) ((void)(fd), (void)(set))
#define FD_ISSET(fd, set) ((void)(fd), (void)(set), 0)

int select(int, fd_set *, fd_set *, fd_set *, struct timeval *);
