/* Translate interface names using the network service's Linux socket ioctls.
   SPDX-License-Identifier: LGPL-2.1-or-later */
#include <asm/sockios.h>
#include <dirent.h>
#include <errno.h>
#include <net/if.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int query(unsigned long request, struct ifreq *ifr) {
    int fd = __socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int ret = __ioctl(fd, request, ifr);
    int saved = errno;
    __close(fd);
    __set_errno(saved);
    return ret;
}

unsigned int __if_nametoindex(const char *name) {
    struct ifreq ifr = {0};
    size_t len = strnlen(name, IFNAMSIZ);
    if (len == IFNAMSIZ) {
        __set_errno(ENODEV);
        return 0;
    }
    memcpy(ifr.ifr_name, name, len + 1);
    if (query(SIOCGIFINDEX, &ifr) == 0)
        return ifr.ifr_ifindex;
    if (errno == ENOENT)
        __set_errno(ENODEV);
    return 0;
}
libc_hidden_def(__if_nametoindex) weak_alias(__if_nametoindex, if_nametoindex)
    libc_hidden_weak(if_nametoindex)

        char *__if_indextoname(unsigned int index, char name[IF_NAMESIZE]) {
    struct ifreq ifr = {.ifr_ifindex = index};
    if (query(SIOCGIFNAME, &ifr) < 0) {
        if (errno == ENODEV || errno == ENOENT)
            __set_errno(ENXIO);
        return NULL;
    }
    memcpy(name, ifr.ifr_name, IF_NAMESIZE);
    return name;
}
weak_alias(__if_indextoname, if_indextoname) libc_hidden_weak(if_indextoname)

    void __if_freenameindex(struct if_nameindex *list) {
    if (list)
        for (struct if_nameindex *p = list; p->if_name; ++p)
            free(p->if_name);
    free(list);
}
libc_hidden_def(__if_freenameindex)
    weak_alias(__if_freenameindex, if_freenameindex)
        libc_hidden_weak(if_freenameindex)

            struct if_nameindex *__if_nameindex(void) {
    DIR *dir = __opendir("/sys/class/net");
    if (!dir)
        return NULL;
    size_t count = 0;
    struct if_nameindex *list = calloc(1, sizeof(*list));
    int err = list ? 0 : ENOBUFS;
    while (!err) {
        __set_errno(0);
        struct dirent64 *entry = __readdir64(dir);
        if (!entry) {
            err = errno;
            break;
        }
        if (entry->d_name[0] == '.')
            continue;
        unsigned int index = __if_nametoindex(entry->d_name);
        if (!index) {
            if (errno != ENODEV)
                err = errno;
            continue;
        }
        struct if_nameindex *more =
            __libc_reallocarray(list, count + 2, sizeof(*list));
        if (!more) {
            err = ENOBUFS;
            break;
        }
        list = more;
        char *name = __strdup(entry->d_name);
        if (!name) {
            err = ENOBUFS;
            break;
        }
        list[count++] = (struct if_nameindex){index, name};
        list[count] = (struct if_nameindex){0};
    }
    __closedir(dir);
    if (err) {
        __if_freenameindex(list);
        __set_errno(err);
        return NULL;
    }
    return list;
}
weak_alias(__if_nameindex, if_nameindex) libc_hidden_weak(if_nameindex)
