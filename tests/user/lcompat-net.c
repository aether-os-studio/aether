#include <aether/net-link.h>
#include <arpa/inet.h>
#include <errno.h>
#include <dirent.h>
#include <net/if.h>
#include <linux/if_packet.h>
#include <poll.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "lcompat-net.h"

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

static int transfer_burst(int fd, const struct sockaddr_ll *address,
                          const unsigned char *header) {
    unsigned char frame[TEST_BURST_FRAME_SIZE], received[sizeof(frame)];
    memcpy(frame, header, ETH_HLEN);
    for (size_t n = ETH_HLEN; n < sizeof(frame); ++n)
        frame[n] = (unsigned char)n;
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (uint32_t first = 0; first < TEST_BURST_FRAMES;
         first += TEST_BURST_WINDOW) {
        for (uint32_t n = first; n < first + TEST_BURST_WINDOW; ++n) {
            memcpy(frame + ETH_HLEN, &n, sizeof(n));
            ssize_t size =
                sendto(fd, frame, sizeof(frame), 0,
                       (const struct sockaddr *)address, sizeof(*address));
            if (size != sizeof(frame))
                return size < 0 ? -errno : -EIO;
        }
        for (uint32_t n = first; n < first + TEST_BURST_WINDOW;) {
            ssize_t size = recv(fd, received, sizeof(received), MSG_DONTWAIT);
            if (size < 0 && errno == EAGAIN) {
                struct pollfd wait = {.fd = fd, .events = POLLIN};
                int ready = poll(&wait, 1, 2000);
                if (ready <= 0) {
                    fprintf(stderr, "lcompat-net: burst stopped at %u\n", n);
                    return ready ? -errno : -ETIMEDOUT;
                }
                continue;
            }
            memcpy(frame + ETH_HLEN, &n, sizeof(n));
            if (size != sizeof(frame) || memcmp(frame, received, sizeof(frame)))
                return -EIO;
            ++n;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    double elapsed = (double)(end.tv_sec - start.tv_sec) +
                     (end.tv_nsec - start.tv_nsec) * 1e-9;
    printf("lcompat-net: %u full frames in each direction, %.1f Mbit/s total\n",
           TEST_BURST_FRAMES,
           (2.0 * TEST_BURST_FRAMES * sizeof(frame) * 8) / elapsed / 1e6);
    return 0;
}

static int transfer(int index, const unsigned char *mac) {
    int fd = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK, htons(TEST_ETHERTYPE));
    if (fd < 0)
        return -errno;
    struct sockaddr_ll addr = {.sll_family = AF_PACKET,
                               .sll_protocol = htons(TEST_ETHERTYPE),
                               .sll_ifindex = index};
    unsigned char frame[TEST_FRAME_SIZE] = {0}, received[2048];
    memcpy(frame, mac, ETH_ALEN);
    memcpy(frame + ETH_ALEN, mac, ETH_ALEN);
    frame[2 * ETH_ALEN - 1] ^= 0x40;
    frame[12] = (unsigned char)(TEST_ETHERTYPE >> 8);
    frame[13] = (unsigned char)TEST_ETHERTYPE;
    memcpy(frame + ETH_HLEN, "frame from stack!", 17);
    int result = -ETIMEDOUT;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        result = -errno;
        goto out;
    }
    ssize_t sent = sendto(fd, frame, sizeof(frame), 0, (struct sockaddr *)&addr,
                          sizeof(addr));
    if (sent != sizeof(frame)) {
        result = sent < 0 ? -errno : -EIO;
        goto out;
    }
    memcpy(frame + ETH_HLEN, "frame from device", 17);
    for (int i = 0; i < 200; ++i) {
        ssize_t n = recv(fd, received, sizeof(received), MSG_DONTWAIT);
        if (n == sizeof(frame) && !memcmp(received, frame, sizeof(frame))) {
            result = transfer_burst(fd, &addr, frame);
            if (result)
                break;
            frame[ETH_HLEN] =
                0; /* Received. The provider may close this tap. */
            sent = sendto(fd, frame, sizeof(frame), 0, (struct sockaddr *)&addr,
                          sizeof(addr));
            result = sent == sizeof(frame) ? 0 : sent < 0 ? -errno : -EIO;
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
    int first_index = wait_interface(addresses[0], 1);
    int second_index = wait_interface(addresses[1], 1);
    int r = first_index < 0               ? first_index
            : second_index < 0            ? second_index
            : first_index == second_index ? -EINVAL
                                          : 0;
    for (size_t i = 0; !r && i < sizeof(addresses) / sizeof(*addresses); ++i) {
        r = transfer(i ? second_index : first_index, addresses[i]);
        if (!r)
            r = wait_interface(addresses[i], 0);
    }
    if (r) {
        fprintf(stderr, "lcompat-net: %s (%d)\n", strerror(-r), r);
        return 1;
    }
    puts("lcompat-net: Ethernet frames crossed both ways and interface "
         "disappeared");
    return 0;
}
