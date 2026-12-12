#include <aether/string.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <linux/if_arp.h>
#include <linux/sockios.h>
#include <sys/ioctl.h>
#include <lcompat/host-thread.h>
#include <lcompat/native.h>
#include <lcompat/net.h>
#include <lkl_host.h>

#include "lcompat-net.h"

static int setup_tap(const unsigned char *mac) {
    long result = lkl_sys_mknodat(LKL_AT_FDCWD, "/test-tun", LKL_S_IFCHR | 0600,
                                  (10U << 8) | 200U);
    if (result < 0 && result != -LKL_EEXIST)
        return (int)result;
    int fd = (int)lkl_sys_open("/test-tun", LKL_O_RDWR | LKL_O_NONBLOCK, 0);
    if (fd < 0)
        return fd;
    struct ifreq req = {.ifr_name = "testtap%d",
                        .ifr_flags = IFF_TAP | IFF_NO_PI};
    result = lkl_sys_ioctl((unsigned int)fd, TUNSETIFF, (unsigned long)&req);
    if (!result) {
        int ctl = (int)lkl_sys_socket(LKL_AF_INET, LKL_SOCK_DGRAM, 0);
        result = ctl;
        if (ctl >= 0) {
            req.ifr_hwaddr.sa_family = ARPHRD_ETHER;
            memcpy(req.ifr_hwaddr.sa_data, mac, ETH_ALEN);
            result = lkl_sys_ioctl((unsigned int)ctl, SIOCSIFHWADDR,
                                   (unsigned long)&req);
            lkl_sys_close((unsigned int)ctl);
        }
    }
    if (result < 0) {
        lkl_sys_close((unsigned int)fd);
        return (int)result;
    }
    return fd;
}

static int exchange(int fd) {
    bool replied = false;
    unsigned echoed = 0;
    for (;;) {
        unsigned char frame[TEST_BURST_FRAME_SIZE];
        long size =
            lkl_sys_read((unsigned int)fd, (char *)frame, sizeof(frame));
        if ((size == TEST_FRAME_SIZE || size == TEST_BURST_FRAME_SIZE) &&
            frame[12] == (unsigned char)(TEST_ETHERTYPE >> 8) &&
            frame[13] == (unsigned char)TEST_ETHERTYPE) {
            if (size == TEST_BURST_FRAME_SIZE && replied) {
                ++echoed;
                if (lkl_sys_write((unsigned int)fd, (const char *)frame,
                                  (size_t)size) != size)
                    return -LKL_EIO;
            } else if (size == TEST_FRAME_SIZE && replied && !frame[ETH_HLEN]) {
                return echoed == TEST_BURST_FRAMES ? 0 : -LKL_EIO;
            } else if (size == TEST_FRAME_SIZE &&
                       !memcmp(frame + ETH_HLEN, "frame from stack!", 17)) {
                memcpy(frame + ETH_HLEN, "frame from device", 17);
                if (lkl_sys_write((unsigned int)fd, (const char *)frame,
                                  (size_t)size) != size)
                    return -LKL_EIO;
                replied = true;
            }
        }
        if (size == -LKL_EAGAIN) {
            struct lkl_pollfd wait = {.fd = fd, .events = LKL_POLLIN};
            long ready = lkl_sys_poll(&wait, 1, 15000);
            if (!ready)
                return -LKL_ETIMEDOUT;
            if (ready < 0 && ready != -LKL_EINTR)
                return (int)ready;
        } else if (size < 0 && size != -LKL_EINTR) {
            return (int)size;
        }
    }
}

int aether_main(const struct aether_bootstrap *boot) {
    aether_lkl_thread_init(boot);
    if (lkl_init(&lkl_host_ops) || lkl_start_kernel("quiet"))
        return 1;
    (void)lkl_sys_mkdir("/sys", 0755);
    int result = (int)lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
    if (result)
        return result;
    int taps[] = {setup_tap(addresses[0]), setup_tap(addresses[1])};
    if (taps[0] < 0 || taps[1] < 0)
        return taps[0] < 0 ? taps[0] : taps[1];
    struct lcompat_net *net = NULL;
    result = lcompat_net_start(boot->management, false, &net);
    for (size_t i = 0; i < sizeof(taps) / sizeof(*taps); ++i) {
        if (!result)
            result = exchange(taps[i]);
        lkl_sys_close((unsigned int)taps[i]);
    }
    lcompat_net_stop(net);
    (void)lkl_sys_halt();
    lkl_cleanup();
    return result;
}
