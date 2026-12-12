#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/errqueue.h>
#include <linux/rtnetlink.h>
#include <netinet/tcp.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(x)                                                             \
    do {                                                                       \
        if (!(x)) {                                                            \
            printf("network: line %d: %s (errno %d: %s)\n", __LINE__, #x,      \
                   errno, strerror(errno));                                    \
            exit(1);                                                           \
        }                                                                      \
    } while (0)
static void udp(int family) {
    int server = socket(family, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    int client = socket(family, SOCK_DGRAM, 0);
    REQUIRE(server >= 0 && client >= 0);
    struct sockaddr_storage address = {0};
    socklen_t size;
    if (family == AF_INET) {
        struct sockaddr_in *v4 = (void *)&address;
        v4->sin_family = AF_INET;
        v4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        size = sizeof(*v4);
    } else {
        struct sockaddr_in6 *v6 = (void *)&address;
        v6->sin6_family = AF_INET6;
        v6->sin6_addr = in6addr_loopback;
        size = sizeof(*v6);
    }
    REQUIRE(bind(server, (void *)&address, size) == 0);
    REQUIRE(getsockname(server, (void *)&address, &size) == 0);
    char buffer[32] = {0};
    int pending = -1;
    REQUIRE(ioctl(server, FIONREAD, &pending) == 0 && pending == 0);
    REQUIRE(recv(server, buffer, sizeof(buffer), 0) == -1 && errno == EAGAIN);
    REQUIRE(sendto(client, "", 0, 0, (void *)&address, size) == 0);
    struct pollfd pollfd = {server, POLLIN, 0};
    REQUIRE(poll(&pollfd, 1, 2000) == 1);
    REQUIRE(ioctl(server, FIONREAD, &pending) == 0 && pending == 0);
    REQUIRE(poll(&pollfd, 1, 0) == 1);
    struct sockaddr_storage source;
    socklen_t source_size = sizeof(source);
    REQUIRE(recvfrom(server, buffer, sizeof(buffer), 0, (void *)&source,
                     &source_size) == 0);
    REQUIRE(source.ss_family == family && source_size == size);
    REQUIRE(sendto(client, "0123456789", 10, 0, (void *)&address, size) == 10);
    REQUIRE(sendto(client, "end", 3, 0, (void *)&address, size) == 3);
    REQUIRE(poll(&pollfd, 1, 2000) == 1);
    REQUIRE(recv(server, buffer, 4, MSG_PEEK | MSG_TRUNC) == 10);
    REQUIRE(ioctl(server, FIONREAD, &pending) == 0 && pending == 10);
    REQUIRE(memcmp(buffer, "0123", 4) == 0);
    struct iovec iov = {buffer, 4};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1};
    REQUIRE(recvmsg(server, &message, 0) == 4 &&
            (message.msg_flags & MSG_TRUNC) != 0);
    REQUIRE(poll(&pollfd, 1, 2000) == 1);
    REQUIRE(ioctl(server, FIONREAD, &pending) == 0 && pending == 3);
    REQUIRE(recv(server, buffer, sizeof(buffer), 0) == 3 &&
            memcmp(buffer, "end", 3) == 0);
    REQUIRE(ioctl(server, FIONREAD, &pending) == 0 && pending == 0);
    REQUIRE(recv(server, buffer, sizeof(buffer), 0) == -1 && errno == EAGAIN);
    REQUIRE(connect(client, (void *)&address, size) == 0);
    REQUIRE(write(client, "connected", 9) == 9);
    REQUIRE(poll(&pollfd, 1, 2000) == 1);
    REQUIRE(read(server, buffer, sizeof(buffer)) == 9 &&
            memcmp(buffer, "connected", 9) == 0);
    close(server);
    close(client);
    printf("network: IPv%d UDP passed\n", family == AF_INET ? 4 : 6);
}
static void ping_datagram(int family) {
    int protocol = family == AF_INET ? IPPROTO_ICMP : IPPROTO_ICMPV6;
    int fd = socket(family, SOCK_DGRAM | SOCK_NONBLOCK, protocol);
    int other = socket(family, SOCK_DGRAM | SOCK_NONBLOCK, protocol);
    REQUIRE(fd >= 0 && other >= 0);
    struct sockaddr_storage peer = {0}, local = {0};
    socklen_t size;
    if (family == AF_INET) {
        struct sockaddr_in *v4 = (void *)&peer;
        v4->sin_family = AF_INET;
        v4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        size = sizeof(*v4);
    } else {
        struct sockaddr_in6 *v6 = (void *)&peer;
        v6->sin6_family = AF_INET6;
        v6->sin6_addr = in6addr_loopback;
        size = sizeof(*v6);
    }
    local = peer;
    if (family == AF_INET)
        ((struct sockaddr_in *)&local)->sin_port = htons(23456);
    else
        ((struct sockaddr_in6 *)&local)->sin6_port = htons(23456);
    REQUIRE(bind(fd, (void *)&local, size) == 0);
    REQUIRE(bind(other, (void *)&local, size) == -1 && errno == EADDRINUSE);
    int one = 1;
    REQUIRE(setsockopt(fd, SOL_SOCKET, SO_TIMESTAMP, &one, sizeof(one)) == 0);
    REQUIRE(setsockopt(fd, family == AF_INET ? SOL_IP : SOL_IPV6,
                       family == AF_INET ? IP_RECVTTL : IPV6_RECVHOPLIMIT, &one,
                       sizeof(one)) == 0);
    REQUIRE(setsockopt(fd, family == AF_INET ? SOL_IP : SOL_IPV6,
                       family == AF_INET ? IP_RECVERR : IPV6_RECVERR, &one,
                       sizeof(one)) == 0);
    REQUIRE(connect(fd, (void *)&peer, size) == 0);
    socklen_t name_size = sizeof(local);
    REQUIRE(getsockname(fd, (void *)&local, &name_size) == 0);
    REQUIRE(name_size == size);
    REQUIRE(family == AF_INET
                ? ((struct sockaddr_in *)&local)->sin_port == htons(23456)
                : ((struct sockaddr_in6 *)&local)->sin6_port == htons(23456));
    unsigned char echo[41] = {0}, reply[64] = {0};
    echo[0] = family == AF_INET ? 8 : 128;
    echo[7] = 7;
    for (size_t i = 8; i < sizeof(echo); ++i)
        echo[i] = (unsigned char)(i * 19);
    REQUIRE(send(fd, echo, sizeof(echo), 0) == sizeof(echo));
    struct pollfd pollfd = {fd, POLLIN, 0};
    REQUIRE(poll(&pollfd, 1, 2000) == 1 && (pollfd.revents & POLLIN));
    unsigned char ancillary[256];
    struct iovec iov = {reply, sizeof(reply)};
    struct msghdr message = {.msg_iov = &iov,
                             .msg_iovlen = 1,
                             .msg_control = ancillary,
                             .msg_controllen = sizeof(ancillary)};
    REQUIRE(recvmsg(fd, &message, MSG_ERRQUEUE | MSG_DONTWAIT) == -1 &&
            errno == EAGAIN);
    REQUIRE(recv(fd, reply, 4, MSG_PEEK | MSG_TRUNC) == sizeof(echo));
    REQUIRE(recvmsg(fd, &message, 0) == sizeof(echo));
    REQUIRE((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) == 0);
    REQUIRE(reply[0] == (family == AF_INET ? 0 : 129) && reply[1] == 0);
    REQUIRE(reply[4] == (23456 >> 8) && reply[5] == (23456 & 255));
    REQUIRE(memcmp(reply + 6, echo + 6, sizeof(echo) - 6) == 0);
    int timestamp = 0, hop_limit = 0;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message); cmsg != NULL;
         cmsg = CMSG_NXTHDR(&message, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SO_TIMESTAMP) {
            struct timeval time;
            REQUIRE(cmsg->cmsg_len == CMSG_LEN(sizeof(time)));
            memcpy(&time, CMSG_DATA(cmsg), sizeof(time));
            REQUIRE(time.tv_sec > 0 && time.tv_usec >= 0 &&
                    time.tv_usec < 1000000);
            timestamp = 1;
        } else {
            int ttl;
            REQUIRE(cmsg->cmsg_level ==
                    (family == AF_INET ? SOL_IP : SOL_IPV6));
            REQUIRE(cmsg->cmsg_type ==
                    (family == AF_INET ? IP_TTL : IPV6_HOPLIMIT));
            REQUIRE(cmsg->cmsg_len == CMSG_LEN(sizeof(ttl)));
            memcpy(&ttl, CMSG_DATA(cmsg), sizeof(ttl));
            REQUIRE(ttl > 0 && ttl <= 255);
            hop_limit = 1;
        }
    }
    REQUIRE(timestamp && hop_limit);
    REQUIRE(recv(fd, reply, sizeof(reply), 0) == -1 && errno == EAGAIN);
    echo[0] = 3;
    REQUIRE(send(fd, echo, sizeof(echo), 0) == -1 && errno == EINVAL);
    close(fd);
    REQUIRE(bind(other, (void *)&local, size) == 0);
    echo[0] = family == AF_INET ? 8 : 128;
    REQUIRE(sendto(other, echo, sizeof(echo), 0, (void *)&peer, size) ==
            sizeof(echo));
    pollfd.fd = other;
    REQUIRE(poll(&pollfd, 1, 2000) == 1);
    REQUIRE(recv(other, reply, sizeof(reply), 0) == sizeof(echo));
    close(other);
    printf("network: IPv%d ICMP datagram, identifier isolation and ancillary "
           "passed\n",
           family == AF_INET ? 4 : 6);
}
static void tcp(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listener >= 0);
    char byte;
    REQUIRE(recv(listener, &byte, 1, MSG_DONTWAIT) == -1 && errno == ENOTCONN);
    int one = 1;
    REQUIRE(setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) ==
            0);
    struct sockaddr_in address = {.sin_family = AF_INET,
                                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    REQUIRE(bind(listener, (void *)&address, sizeof(address)) == 0);
    socklen_t size = sizeof(address);
    REQUIRE(getsockname(listener, (void *)&address, &size) == 0);
    REQUIRE(listen(listener, 8) == 0);
    int pending = -1;
    REQUIRE(ioctl(listener, FIONREAD, &pending) == -1 && errno == EINVAL);
    REQUIRE(recv(listener, &byte, 1, MSG_DONTWAIT) == -1 && errno == ENOTCONN);
    struct pollfd listening = {listener, POLLIN, 0};
    REQUIRE(poll(&listening, 1, 0) == 0 && listening.revents == 0);
    int client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    REQUIRE(client >= 0);
    int connected = connect(client, (void *)&address, size);
    REQUIRE(connected == 0 || (connected == -1 && errno == EINPROGRESS));
    struct pollfd pollfd = {client, POLLOUT, 0};
    REQUIRE(poll(&pollfd, 1, 2000) == 1);
    int error = -1;
    size = sizeof(error);
    REQUIRE(getsockopt(client, SOL_SOCKET, SO_ERROR, &error, &size) == 0 &&
            error == 0);
    REQUIRE(fcntl(client, F_SETFL, 0) == 0);
    REQUIRE(write(client, "a", 1) == 1);
    REQUIRE(usleep(20000) == 0);
    struct sockaddr_in peer = {0}, local = {0};
    size = sizeof(peer);
    int server = accept(listener, (void *)&peer, &size);
    REQUIRE(server >= 0 && size == sizeof(peer) && peer.sin_family == AF_INET);
    size = sizeof(local);
    REQUIRE(getsockname(client, (void *)&local, &size) == 0 &&
            peer.sin_port == local.sin_port &&
            peer.sin_addr.s_addr == local.sin_addr.s_addr);
    REQUIRE(ioctl(server, FIONREAD, &pending) == 0 && pending == 1);
    REQUIRE(ioctl(server, FIONREAD, NULL) == -1 && errno == EFAULT);
    struct pollfd queued = {server, POLLIN, 0};
    REQUIRE(poll(&queued, 1, 0) == 1 && (queued.revents & POLLIN) != 0);
    REQUIRE(read(server, &byte, 1) == 1 && byte == 'a');
    REQUIRE(ioctl(server, FIONREAD, &pending) == 0 && pending == 0);
    REQUIRE(recv(server, &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    REQUIRE(setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) ==
            0);
    unsigned char *data = malloc(100000), *received = malloc(100000);
    REQUIRE(data != NULL && received != NULL);
    for (size_t i = 0; i < 100000; ++i)
        data[i] = (unsigned char)(i * 31U);
    size_t sent = 0, taken = 0;
    while (sent < 100000) {
        ssize_t count = write(client, data + sent, 100000 - sent);
        REQUIRE(count > 0);
        sent += (size_t)count;
    }
    for (int attempt = 0; attempt < 2000; ++attempt) {
        REQUIRE(ioctl(server, FIONREAD, &pending) == 0);
        if (pending == 100000)
            break;
        REQUIRE(usleep(1000) == 0);
    }
    REQUIRE(pending == 100000);
    int read_alias = dup(server);
    REQUIRE(read_alias >= 0);
    for (int query = 0; query < 10000; ++query)
        REQUIRE(ioctl(read_alias, TIOCINQ, &pending) == 0 && pending == 100000);
    REQUIRE(syscall(SYS_ioctl, read_alias, FIONREAD, &pending) == 0 &&
            pending == 100000);
    REQUIRE(read(read_alias, received, 4093) == 4093);
    REQUIRE(ioctl(server, FIONREAD, &pending) == 0 && pending == 95907 &&
            close(read_alias) == 0);
    taken = 4093;
    while (taken < sent) {
        ssize_t count = read(server, received + taken, sent - taken);
        REQUIRE(count > 0);
        taken += (size_t)count;
    }
    REQUIRE(memcmp(data, received, sent) == 0);
    REQUIRE(ioctl(server, FIONREAD, &pending) == 0 && pending == 0);
    int file = memfd_create("tcp-sendfile", 0);
    REQUIRE(file >= 0 && write(file, data, 100000) == 100000);
    off_t offset = 3;
    taken = 3;
    while (offset < 100000) {
        ssize_t count = sendfile(client, file, &offset, 100000);
        REQUIRE(count > 0 && offset == (off_t)taken + count);
        size_t remaining = (size_t)count;
        while (remaining != 0) {
            count = read(server, received + taken, remaining);
            REQUIRE(count > 0);
            remaining -= (size_t)count;
            taken += (size_t)count;
        }
    }
    REQUIRE(memcmp(data + 3, received + 3, 99997) == 0 &&
            lseek(file, 0, SEEK_CUR) == 100000);
    REQUIRE(sendfile(client, file, &offset, 1) == 0 && close(file) == 0);
    REQUIRE(write(client, "tail", 4) == 4 && shutdown(client, SHUT_WR) == 0);
    REQUIRE(read(server, received, 2) == 2 &&
            read(server, received + 2, 2) == 2 &&
            memcmp(received, "tail", 4) == 0);
    REQUIRE(read(server, received, 1) == 0);
    struct pollfd half = {server, POLLIN | POLLOUT | POLLRDHUP, 0};
    REQUIRE(poll(&half, 1, 0) == 1);
    REQUIRE((half.revents & (POLLIN | POLLOUT | POLLRDHUP)) ==
            (POLLIN | POLLOUT | POLLRDHUP));
    REQUIRE((half.revents & (POLLHUP | POLLERR)) == 0);
    int half_epoll = epoll_create1(0);
    struct epoll_event half_event = {.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP};
    REQUIRE(half_epoll >= 0 &&
            epoll_ctl(half_epoll, EPOLL_CTL_ADD, server, &half_event) == 0);
    REQUIRE(epoll_wait(half_epoll, &half_event, 1, 0) == 1);
    REQUIRE((half_event.events & (EPOLLIN | EPOLLOUT | EPOLLRDHUP)) ==
            (EPOLLIN | EPOLLOUT | EPOLLRDHUP));
    REQUIRE((half_event.events & (EPOLLHUP | EPOLLERR)) == 0 &&
            close(half_epoll) == 0);
    REQUIRE(write(server, "reply", 5) == 5);
    REQUIRE(read(client, received, 5) == 5 &&
            memcmp(received, "reply", 5) == 0);
    int duplicate = dup(server);
    REQUIRE(duplicate >= 0 && read(duplicate, received, 1) == 0);
    REQUIRE(shutdown(server, SHUT_RD) == 0);
    close(server);
    REQUIRE(shutdown(duplicate, SHUT_WR) == 0);
    REQUIRE(read(client, received, 1) == 0);
    close(duplicate);
    close(client);
    close(listener);
    free(received);
    free(data);
    printf(
        "network: TCP connect/accept, large transfer and half-close passed\n");
}
static void tcp_reuse(void) {
    int one = 1;
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in server = {.sin_family = AF_INET,
                                 .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(server);
    REQUIRE(listener >= 0 && setsockopt(listener, SOL_SOCKET, SO_REUSEADDR,
                                        &one, sizeof(one)) == 0);
    REQUIRE(bind(listener, (void *)&server, size) == 0 &&
            listen(listener, 8) == 0);
    REQUIRE(getsockname(listener, (void *)&server, &size) == 0);
    struct sockaddr_in local = {.sin_family = AF_INET,
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    for (int round = 0; round < 32; ++round) {
        int client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        REQUIRE(client >= 0 && setsockopt(client, SOL_SOCKET, SO_REUSEADDR,
                                          &one, sizeof(one)) == 0);
        REQUIRE(bind(client, (void *)&local, sizeof(local)) == 0);
        REQUIRE(getsockname(client, (void *)&local, &size) == 0);
        int connected = connect(client, (void *)&server, sizeof(server));
        REQUIRE(connected == 0 || (connected == -1 && errno == EINPROGRESS));
        struct pollfd ready = {listener, POLLIN, 0};
        REQUIRE(poll(&ready, 1, 2000) == 1);
        struct {
            uint16_t family, guard;
        } peer = {0, 0xbeef};
        socklen_t peer_size = sizeof(peer.family);
        int accepted = accept(listener, (void *)&peer, &peer_size);
        REQUIRE(accepted >= 0 && peer.family == AF_INET &&
                peer.guard == 0xbeef &&
                peer_size == sizeof(struct sockaddr_in));
        REQUIRE(accepted >= 0 && write(accepted, "x", 1) == 1 &&
                close(accepted) == 0);
        ready = (struct pollfd){client, POLLIN, 0};
        REQUIRE(poll(&ready, 1, 2000) == 1);
        char byte;
        REQUIRE(read(client, &byte, 1) == 1 && byte == 'x');
        REQUIRE(poll(&ready, 1, 2000) == 1 && read(client, &byte, 1) == 0);
        REQUIRE(close(client) == 0 && usleep(20000) == 0);
    }
    REQUIRE(close(listener) == 0);
    puts("network: loopback reconnect preserves both sequence spaces passed");
}

static void tcp_exit(void) {
    int one = 1;
    struct sockaddr_in address = {.sin_family = AF_INET,
                                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    for (int round = 0; round < 16; ++round) {
        int listener = socket(AF_INET, SOCK_STREAM, 0), gate[2];
        REQUIRE(listener >= 0 && pipe(gate) == 0);
        REQUIRE(setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one,
                           sizeof(one)) == 0);
        REQUIRE(bind(listener, (void *)&address, size) == 0 &&
                listen(listener, 8) == 0);
        REQUIRE(getsockname(listener, (void *)&address, &size) == 0);
        pid_t child = fork();
        REQUIRE(child >= 0);
        if (child == 0) {
            char byte;
            close(gate[1]);
            _exit(read(gate[0], &byte, 1) == 1 ? 0 : 1);
        }
        REQUIRE(close(listener) == 0 && close(gate[0]) == 0);
        int client = socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(client >= 0 && connect(client, (void *)&address, size) == 0);
        REQUIRE(write(client, "queued", 6) == 6);
        REQUIRE(write(gate[1], "x", 1) == 1 && close(gate[1]) == 0);
        siginfo_t ended;
        REQUIRE(waitid(P_PID, (id_t)child, &ended, WEXITED | WNOWAIT) == 0 &&
                ended.si_pid == child && ended.si_status == 0);
        listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        REQUIRE(listener >= 0);
        REQUIRE(setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one,
                           sizeof(one)) == 0);
        REQUIRE(bind(listener, (void *)&address, size) == 0 &&
                listen(listener, 8) == 0);
        REQUIRE(accept(listener, NULL, NULL) == -1 && errno == EAGAIN);
        REQUIRE(close(client) == 0 && close(listener) == 0);
        int status;
        REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
                WEXITSTATUS(status) == 0);
    }
    puts("network: exited processes release listeners and queued connections "
         "passed");
}

static int routes(int type, int family) {
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    REQUIRE(fd >= 0);
    struct sockaddr_nl local = {.nl_family = AF_NETLINK};
    REQUIRE(bind(fd, (void *)&local, sizeof(local)) == 0);
    socklen_t local_size = sizeof(local);
    REQUIRE(getsockname(fd, (void *)&local, &local_size) == 0);
    REQUIRE(local_size == sizeof(local) && local.nl_pid != 0);
    struct {
        struct nlmsghdr header;
        struct rtgenmsg body;
    } request = {.header = {.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtgenmsg)),
                            .nlmsg_type = (unsigned short)type,
                            .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP,
                            .nlmsg_seq = 123},
                 .body = {.rtgen_family = (unsigned char)family}};
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    int set = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN | EPOLLOUT | EPOLLET,
                                .data.fd = fd};
    REQUIRE(set >= 0 && epoll_ctl(set, EPOLL_CTL_ADD, fd, &event) == 0);
    struct pollfd pending = {.fd = set, .events = POLLIN};
    REQUIRE(poll(&pending, 1, 0) == 1 && pending.revents == POLLIN);
    REQUIRE(epoll_wait(set, &event, 1, 0) == 1 && event.events == EPOLLOUT);
    REQUIRE(poll(&pending, 1, 0) == 0);
    REQUIRE(epoll_wait(set, &event, 1, 0) == 0);
    /* Publish from another process after the parent starts waiting. */
    pid_t child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        usleep(10000);
        ssize_t sent = sendto(fd, &request, request.header.nlmsg_len, 0,
                              (void *)&kernel, sizeof(kernel));
        _exit(sent == request.header.nlmsg_len ? 0 : 1);
    }
    REQUIRE(epoll_wait(set, &event, 1, 2000) == 1 && event.data.fd == fd &&
            event.events == EPOLLIN);
    REQUIRE(poll(&pending, 1, 0) == 0);
    REQUIRE(epoll_wait(set, &event, 1, 0) == 0);
    event.events = EPOLLIN | EPOLLOUT | EPOLLET;
    REQUIRE(epoll_ctl(set, EPOLL_CTL_MOD, fd, &event) == 0);
    REQUIRE(epoll_wait(set, &event, 1, 0) == 1 &&
            event.events == (EPOLLIN | EPOLLOUT));
    REQUIRE(epoll_wait(set, &event, 1, 0) == 0);
    int status;
    REQUIRE(waitpid(child, &status, 0) == child && status == 0);
    unsigned char bytes[8192];
    struct sockaddr_nl sender = {0};
    socklen_t sender_size = sizeof(sender);
    ssize_t length =
        recvfrom(fd, bytes, sizeof(bytes), 0, (void *)&sender, &sender_size);
    REQUIRE(length > 0);
    REQUIRE(sender_size == sizeof(sender) && sender.nl_pid == 0);
    int count = 0, done = 0, external = 0;
    for (struct nlmsghdr *header = (void *)bytes; NLMSG_OK(header, length);
         header = NLMSG_NEXT(header, length)) {
        REQUIRE(header->nlmsg_seq == 123);
        REQUIRE(header->nlmsg_pid == local.nl_pid);
        REQUIRE(header->nlmsg_type != NLMSG_ERROR);
        if (header->nlmsg_type == NLMSG_DONE) {
            done = 1;
            break;
        }
        ++count;
        if (header->nlmsg_type == RTM_NEWADDR) {
            struct ifaddrmsg *addr = NLMSG_DATA(header);
            if (addr->ifa_family == AF_INET && addr->ifa_scope != RT_SCOPE_HOST)
                external = 1;
        }
    }
    REQUIRE(done && count > 0);
    REQUIRE(sendto(fd, &request, request.header.nlmsg_len, 0, (void *)&kernel,
                   sizeof(kernel)) == request.header.nlmsg_len);
    REQUIRE(poll(&pending, 1, 0) == 1 && pending.revents == POLLIN);
    REQUIRE(epoll_wait(set, &event, 1, 0) == 1 && event.events == EPOLLIN);
    int alias = dup(fd);
    event.events = EPOLLOUT | EPOLLET;
    event.data.fd = alias;
    REQUIRE(alias >= 0 && epoll_ctl(set, EPOLL_CTL_ADD, alias, &event) == 0);
    REQUIRE(epoll_wait(set, &event, 1, 0) == 1 && event.data.fd == alias &&
            event.events == EPOLLOUT);
    REQUIRE(epoll_wait(set, &event, 1, 0) == 0);
    event.events = EPOLLIN | EPOLLET;
    REQUIRE(epoll_ctl(set, EPOLL_CTL_MOD, alias, &event) == 0);
    event.data.fd = fd;
    REQUIRE(epoll_ctl(set, EPOLL_CTL_MOD, fd, &event) == 0);
    REQUIRE(epoll_wait(set, &event, 1, 0) == 1 && event.events == EPOLLIN);
    int first = event.data.fd;
    REQUIRE(first == alias || first == fd);
    REQUIRE(poll(&pending, 1, 0) == 1 && pending.revents == POLLIN);
    REQUIRE(epoll_wait(set, &event, 1, 0) == 1 && event.events == EPOLLIN &&
            event.data.fd == (first == alias ? fd : alias));
    REQUIRE(epoll_wait(set, &event, 1, 0) == 0);
    event.data.fd = fd;
    REQUIRE(epoll_ctl(set, EPOLL_CTL_MOD, fd, &event) == 0);
    for (int turn = 0; turn < 2; ++turn)
        REQUIRE(epoll_wait(set, &event, 1, 0) == 1 && event.data.fd == fd &&
                event.events == EPOLLIN);
    REQUIRE(close(alias) == 0 && close(set) == 0);
    close(fd);
    return external;
}
static void wire(void) {
    /* The network check exposes QEMU's guestfwd TCP echo at this address. */
    int configured = 0;
    for (int i = 0; i < 100; ++i) {
        if (routes(RTM_GETADDR, AF_INET)) {
            configured = 1;
            break;
        }
        usleep(100000);
    }
    REQUIRE(configured);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(12345)};
    REQUIRE(inet_pton(AF_INET, "10.0.2.100", &peer.sin_addr) == 1);
    REQUIRE(connect(fd, (void *)&peer, sizeof(peer)) == 0);
    char sent[4096], received[4096];
    memset(sent, 0x5a, sizeof(sent));
    REQUIRE(write(fd, sent, sizeof(sent)) == sizeof(sent));
    size_t taken = 0;
    while (taken < sizeof(sent)) {
        ssize_t count = read(fd, received + taken, sizeof(sent) - taken);
        REQUIRE(count > 0);
        taken += (size_t)count;
    }
    REQUIRE(memcmp(sent, received, sizeof(sent)) == 0);
    close(fd);
    printf("network: virtio-net DHCP and external TCP echo passed\n");
}
static void ping_error_queue(void) {
    /* slirp's host ICMP socket rejects broadcast sends and returns a real
     * ICMP destination-unreachable packet to the guest. No Internet is needed.
     */
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_ICMP);
    REQUIRE(fd >= 0);
    int one = 1;
    REQUIRE(setsockopt(fd, SOL_IP, IP_RECVERR, &one, sizeof(one)) == 0);
    REQUIRE(setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)) == 0);
    struct sockaddr_in peer = {.sin_family = AF_INET,
                               .sin_addr.s_addr = htonl(INADDR_BROADCAST)};
    REQUIRE(connect(fd, (void *)&peer, sizeof(peer)) == 0);
    unsigned char echo[16] = {8, 0, 0, 0, 0, 0, 0, 11};
    REQUIRE(send(fd, echo, sizeof(echo), 0) == sizeof(echo));
    int epollfd = epoll_create1(0);
    REQUIRE(epollfd >= 0);
    struct epoll_event watch = {.events = 0, .data.fd = fd};
    REQUIRE(epoll_ctl(epollfd, EPOLL_CTL_ADD, fd, &watch) == 0);
    struct pollfd pollfd = {fd, 0, 0};
    REQUIRE(poll(&pollfd, 1, 3000) == 1 && (pollfd.revents & POLLERR));
    REQUIRE(epoll_wait(epollfd, &watch, 1, 0) == 1);
    REQUIRE(watch.data.fd == fd && (watch.events & EPOLLERR) != 0);
    unsigned char reply[64], ancillary[256];
    struct sockaddr_in destination = {0};
    struct iovec iov = {reply, sizeof(reply)};
    struct msghdr message = {.msg_name = &destination,
                             .msg_namelen = sizeof(destination),
                             .msg_iov = &iov,
                             .msg_iovlen = 1,
                             .msg_control = ancillary,
                             .msg_controllen = sizeof(ancillary)};
    REQUIRE(recvmsg(fd, &message, MSG_ERRQUEUE | MSG_DONTWAIT) >= 8);
    REQUIRE((message.msg_flags & MSG_ERRQUEUE) != 0);
    REQUIRE((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) == 0);
    REQUIRE(destination.sin_addr.s_addr == peer.sin_addr.s_addr);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message);
    REQUIRE(cmsg != NULL && cmsg->cmsg_level == SOL_IP &&
            cmsg->cmsg_type == IP_RECVERR);
    REQUIRE(cmsg->cmsg_len == CMSG_LEN(sizeof(struct sock_extended_err) +
                                       sizeof(struct sockaddr_in)));
    struct sock_extended_err *error = (void *)CMSG_DATA(cmsg);
    REQUIRE(error->ee_origin == SO_EE_ORIGIN_ICMP);
    REQUIRE(error->ee_errno == EHOSTUNREACH && error->ee_type == 3 &&
            error->ee_code == 0);
    struct sockaddr_in *offender = (void *)SO_EE_OFFENDER(error);
    REQUIRE(offender->sin_family == AF_INET);
    REQUIRE(ntohl(offender->sin_addr.s_addr) == 0x0a000202);
    REQUIRE(reply[0] == 8 && reply[7] == 11);
    REQUIRE(recvmsg(fd, &message, MSG_ERRQUEUE | MSG_DONTWAIT) == -1 &&
            errno == EAGAIN);
    REQUIRE(poll(&pollfd, 1, 0) == 0);
    REQUIRE(epoll_wait(epollfd, &watch, 1, 0) == 0);
    int error_value = -1;
    socklen_t error_size = sizeof(error_value);
    REQUIRE(getsockopt(fd, SOL_SOCKET, SO_ERROR, &error_value, &error_size) ==
            0);
    REQUIRE(error_value == 0);
    close(epollfd);
    close(fd);
    puts("network: ICMP unreachable, error queue and poll/epoll errors passed");
}
int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    udp(AF_INET);
    udp(AF_INET6);
    ping_datagram(AF_INET);
    ping_datagram(AF_INET6);
    tcp();
    tcp_reuse();
    tcp_exit();
    routes(RTM_GETLINK, AF_UNSPEC);
    routes(RTM_GETADDR, AF_UNSPEC);
    routes(RTM_GETROUTE, AF_UNSPEC);
    printf("network: rtnetlink multipart dumps passed\n");
    wire();
    ping_error_queue();
    return 0;
}
