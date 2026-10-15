/* Deterministic DNS peer for curl's real glibc resolver path. */
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in local = {.sin_family = AF_INET,
                                .sin_port = htons(53),
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (fd < 0 || bind(fd, (void *)&local, sizeof(local)) != 0)
        return 1;
    puts("dns: ready");
    fflush(stdout);
    for (;;) {
        unsigned char bytes[512];
        struct sockaddr_storage peer;
        socklen_t size = sizeof(peer);
        ssize_t received =
            recvfrom(fd, bytes, sizeof(bytes), 0, (void *)&peer, &size);
        if (received < 0)
            return 1;
        static const unsigned char name[] = {6, 'a', 'e', 't', 'h', 'e', 'r',
                                             4, 't', 'e', 's', 't', 0};
        size_t question = 12 + sizeof(name) + 4;
        if ((size_t)received != question || bytes[2] != 1 || bytes[3] != 0 ||
            bytes[4] != 0 || bytes[5] != 1 ||
            memcmp(bytes + 12, name, sizeof(name)) != 0 ||
            bytes[question - 2] != 0 || bytes[question - 1] != 1)
            return 1;
        unsigned int type =
            (unsigned int)bytes[question - 4] * 256 + bytes[question - 3];
        if (type != 1 && type != 28)
            return 1;
        bytes[2] = 0x81;
        bytes[3] = 0x80;
        memset(bytes + 6, 0, 6);
        size_t length = question;
        if (type == 1) {
            static const unsigned char answer[] = {
                0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, 10, 0, 2, 100};
            bytes[7] = 1;
            memcpy(bytes + length, answer, sizeof(answer));
            length += sizeof(answer);
        }
        if (sendto(fd, bytes, length, 0, (void *)&peer, size) !=
            (ssize_t)length)
            return 1;
    }
}
