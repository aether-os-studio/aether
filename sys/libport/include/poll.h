#pragma once
#include <signal.h>
#include <time.h>
typedef size_t nfds_t;
struct pollfd {
    int fd;
    short events, revents;
};
#define POLLIN 1
#define POLLOUT 2
#define POLLERR 4
#define POLLHUP 8
#define POLLNVAL 16
#define POLLPRI 32
#define POLLRDNORM POLLIN
#define POLLRDBAND POLLPRI
int poll(struct pollfd *, nfds_t, int);
int ppoll(struct pollfd *, nfds_t, const struct timespec *, const sigset_t *);
