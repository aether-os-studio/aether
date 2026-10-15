/* Extended ICMP reporting is an optional resolver optimization. Aether sockets
   which do not implement Linux's error queue still support ordinary DNS UDP. */
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>

int __res_enable_icmp(int family, int fd) {
    int level, option;
    if (family == AF_INET) {
        level = SOL_IP;
        option = IP_RECVERR;
    } else if (family == AF_INET6) {
        level = SOL_IPV6;
        option = IPV6_RECVERR;
    } else {
        __set_errno(EAFNOSUPPORT);
        return -1;
    }
    int saved_errno = errno;
    int one = 1;
    int result = __setsockopt(fd, level, option, &one, sizeof(one));
    if (result < 0 &&
        (errno == ENOSYS || errno == ENOPROTOOPT || errno == EOPNOTSUPP)) {
        __set_errno(saved_errno);
        return 0;
    }
    return result;
}
