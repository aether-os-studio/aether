#pragma once
#include <port-ipc.h>
#include <unistd.h>

typedef struct _XtransConnInfo {
    int fd;
} *XtransConnInfo;

void xwl_listen(void);
XtransConnInfo xwl_connection(int fd);
void xwl_close(XtransConnInfo connection);
static inline int xwl_read(XtransConnInfo c, void *data, size_t size) {
    return (int)port_stream_read(c->fd, data, size);
}
static inline int xwl_writev(XtransConnInfo c, const struct iovec *iov,
                             int count) {
    return (int)port_stream_writev(c->fd, iov, count);
}
