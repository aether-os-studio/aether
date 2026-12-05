#include <aether/net-link.h>
#include <arpa/inet.h>
#include <errno.h>
#include <dirent.h>
#include <linux/if_ether.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netpacket/packet.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <lcompat/net.h>
#include <lkl_host.h>

static const unsigned char addresses[][ETH_ALEN] = {
    {2, 0x31, 0x76, 0x43, 0x99, 1}, {2, 0x31, 0x76, 0x43, 0x99, 2}};
static const uint16_t protocol = 0x88b5;

static int native_index(const unsigned char *mac) {
    DIR *dir = opendir("/sys/class/net");
    if (!dir)
        return -errno;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    int index = fd < 0 ? -errno : 0;
    struct dirent *entry;
    while (fd >= 0 && (entry = readdir(dir))) {
        if (entry->d_name[0] == '.' || strlen(entry->d_name) >= IFNAMSIZ)
            continue;
        struct ifreq req = {0};
        strcpy(req.ifr_name, entry->d_name);
        if (!ioctl(fd, SIOCGIFHWADDR, &req) &&
            !memcmp(req.ifr_hwaddr.sa_data, mac, ETH_ALEN) &&
            !ioctl(fd, SIOCGIFINDEX, &req)) {
            index = req.ifr_ifindex;
            break;
        }
    }
    if (fd >= 0)
        close(fd);
    closedir(dir);
    return index;
}

static int wait_interface(const unsigned char *mac, int present) {
    for (int attempt = 0; attempt < 200; ++attempt) {
        int idx = native_index(mac);
        if (idx >= 0 && (idx != 0) == present)
            return idx;
        usleep(10000);
    }
    return -ETIMEDOUT;
}

static int setup_tap(const unsigned char *mac) {
    long r = lkl_sys_mknodat(LKL_AT_FDCWD, "/test-tun", LKL_S_IFCHR | 0600,
                             (10U << 8) | 200U);
    if (r < 0 && r != -LKL_EEXIST)
        return (int)r;
    int fd = (int)lkl_sys_open("/test-tun", LKL_O_RDWR | LKL_O_NONBLOCK, 0);
    if (fd < 0)
        return fd;
    struct ifreq req = {.ifr_name = "testtap%d",
                        .ifr_flags = IFF_TAP | IFF_NO_PI};
    r = lkl_sys_ioctl(fd, TUNSETIFF, (unsigned long)&req);
    if (!r) {
        int ctl = (int)lkl_sys_socket(AF_INET, SOCK_DGRAM, 0);
        r = ctl;
        if (ctl >= 0) {
            req.ifr_hwaddr.sa_family = ARPHRD_ETHER;
            memcpy(req.ifr_hwaddr.sa_data, mac, ETH_ALEN);
            r = lkl_sys_ioctl(ctl, SIOCSIFHWADDR, (unsigned long)&req);
            lkl_sys_close((unsigned int)ctl);
        }
    }
    if (r < 0) {
        lkl_sys_close((unsigned int)fd);
        return (int)r;
    }
    return fd;
}

static int transfer(int tap, int index, const unsigned char *mac) {
    int fd = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK, htons(protocol));
    if (fd < 0)
        return -errno;
    struct sockaddr_ll addr = {.sll_family = AF_PACKET,
                               .sll_protocol = htons(protocol),
                               .sll_ifindex = index};
    unsigned char frame[64] = {0}, received[2048];
    memcpy(frame, mac, ETH_ALEN);
    memcpy(frame + 6, mac, ETH_ALEN);
    frame[6 + 5] ^= 0x40;
    frame[12] = (unsigned char)(protocol >> 8);
    frame[13] = (unsigned char)protocol;
    memcpy(frame + 14, "frame from device", 17);
    int result = -ETIMEDOUT;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        result = -errno;
        goto out;
    }
    if (lkl_sys_write(tap, (char *)frame, sizeof(frame)) != sizeof(frame))
        goto out;
    for (int i = 0; i < 200; ++i) {
        ssize_t n = recv(fd, received, sizeof(received), MSG_DONTWAIT);
        if (n == sizeof(frame) && !memcmp(received, frame, sizeof(frame))) {
            result = 0;
            break;
        }
        usleep(10000);
    }
    if (result)
        goto out;
    memcpy(frame + 14, "frame from stack!", 17);
    ssize_t sent = sendto(fd, frame, sizeof(frame), 0, (struct sockaddr *)&addr,
                          sizeof(addr));
    if (sent != sizeof(frame)) {
        result = sent < 0 ? -errno : -EIO;
        goto out;
    }
    result = -ETIMEDOUT;
    for (int i = 0; i < 200; ++i) {
        long n = lkl_sys_read(tap, (char *)received, sizeof(received));
        if (n == sizeof(frame) && !memcmp(received, frame, sizeof(frame))) {
            result = 0;
            break;
        }
        usleep(10000);
    }
out:
    close(fd);
    return result;
}

int main(void) {
    pid_t child = fork();
    if (!child)
        _exit(setuid(65534) || aether_net_link_endpoint() != -EPERM);
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || status) {
        puts("lcompat-net: unprivileged registration check failed");
        return 1;
    }
    if (lkl_init(&lkl_host_ops) || lkl_start_kernel("quiet"))
        return 1;
    lkl_sys_mkdir("/sys", 0755);
    int r = (int)lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
    int first = r < 0 ? r : setup_tap(addresses[0]);
    int second = first < 0 ? first : setup_tap(addresses[1]);
    struct lcompat_net *net = NULL;
    r = second < 0 ? second : lcompat_net_start(false, &net);
    int first_index = r ? r : wait_interface(addresses[0], 1);
    int second_index =
        first_index < 0 ? first_index : wait_interface(addresses[1], 1);
    r = second_index < 0              ? second_index
        : first_index == second_index ? -EINVAL
                                      : 0;
    if (!r)
        r = transfer(first, first_index, addresses[0]);
    if (first >= 0)
        lkl_sys_close((unsigned int)first);
    if (!r)
        r = wait_interface(addresses[0], 0);
    if (!r)
        r = transfer(second, second_index, addresses[1]);
    fprintf(stderr, "lcompat-net: both frame exchanges returned %d\n", r);
    if (second >= 0)
        lkl_sys_close((unsigned int)second);
    if (!r)
        r = wait_interface(addresses[1], 0);
    fprintf(stderr, "lcompat-net: teardown after interface removal (%d)\n", r);
    lcompat_net_stop(net);
    fputs("lcompat-net: network worker stopped\n", stderr);
    lkl_sys_halt();
    lkl_cleanup();
    if (r) {
        fprintf(stderr, "lcompat-net: %s (%d)\n", strerror(-r), r);
        return 1;
    }
    puts("lcompat-net: Ethernet frames crossed both ways and interface "
         "disappeared");
    return 0;
}
