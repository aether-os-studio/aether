#ifndef AETHER_LKL_UAPI_SOCKET_H
#define AETHER_LKL_UAPI_SOCKET_H

/* Linux UAPI interface declarations embed this socket address. */
struct sockaddr {
    unsigned short sa_family;
    char sa_data[14];
};

#endif
