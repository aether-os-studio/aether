#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int default_route(void) {
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (fd < 0)
        return -1;
    struct sockaddr_nl local = {.nl_family = AF_NETLINK};
    if (bind(fd, (void *)&local, sizeof(local)) < 0) {
        close(fd);
        return -1;
    }
    struct {
        struct nlmsghdr header;
        struct rtgenmsg body;
    } request = {.header = {.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtgenmsg)),
                            .nlmsg_type = RTM_GETROUTE,
                            .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP,
                            .nlmsg_seq = 1},
                 .body = {.rtgen_family = AF_INET}};
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    if (sendto(fd, &request, request.header.nlmsg_len, 0, (void *)&kernel,
               sizeof(kernel)) != (ssize_t)request.header.nlmsg_len) {
        close(fd);
        return -1;
    }
    unsigned char bytes[16384];
    int found = 0;
    for (;;) {
        ssize_t length = recv(fd, bytes, sizeof(bytes), 0);
        if (length < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        for (struct nlmsghdr *header = (void *)bytes; NLMSG_OK(header, length);
             header = NLMSG_NEXT(header, length)) {
            if (header->nlmsg_type == NLMSG_DONE)
                goto done;
            if (header->nlmsg_type != RTM_NEWROUTE)
                continue;
            struct rtmsg *route = NLMSG_DATA(header);
            if (route->rtm_family != AF_INET || route->rtm_dst_len != 0 ||
                route->rtm_table != RT_TABLE_MAIN)
                continue;
            found = 1;
        }
    }
done:
    close(fd);
    return found ? 0 : -1;
}

int main(int argc, char **argv) {
    unsigned int seconds =
        argc > 1 ? (unsigned int)strtoul(argv[1], NULL, 10) : 10;
    if (seconds == 0 || seconds > 60)
        return 1;
    for (unsigned int attempt = 0; attempt < seconds * 10U; ++attempt) {
        if (default_route() == 0)
            return 0;
        usleep(100000);
    }
    puts("curlwait: no default route");
    return 1;
}
