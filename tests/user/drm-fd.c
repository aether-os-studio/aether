/* Pass a DRM open file to another process after closing the original fd. */

#include <drmioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int check_close(void) {
    struct timespec start, end;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        return 1;
    /* Exercise the race between last-descriptor teardown in posixd and
     * CLOSE from libc. A missed reply wake costs a full second. */
    for (int attempt = 0; attempt < 16; ++attempt) {
        int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            perror("card: open render node");
            return 1;
        }
        if (close(fd) != 0) {
            perror("card: close render node");
            return 1;
        }
    }
    if (clock_gettime(CLOCK_MONOTONIC, &end) != 0)
        return 1;
    long elapsed_ms = (end.tv_sec - start.tv_sec) * 1000 +
                      (end.tv_nsec - start.tv_nsec) / 1000000;
    if (elapsed_ms >= 900) {
        printf(
            "card: render device close waited for liveness polling (%ld ms)\n",
            elapsed_ms);
        return 1;
    }
    printf("card: 16 render node opens and closes took %ld ms\n", elapsed_ms);
    return 0;
}

int main(void) {
    int sockets[2];
    int fd;
    for (int attempt = 0;; ++attempt) {
        fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        if (fd >= 0 || attempt == 100 || (errno != ENOENT && errno != ENODEV))
            break;
        usleep(10000);
    }
    struct drm_auth original = {0};
    if (fd < 0) {
        perror("card: open primary node");
        return 1;
    }
    if (ioctl(fd, DRM_IOCTL_GET_MAGIC, &original) != 0 || original.magic == 0) {
        fprintf(stderr, "card: GET_MAGIC returned %u (errno %d)\n",
                original.magic, errno);
        return 1;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) {
        perror("card: socketpair");
        return 1;
    }

    char byte = 'd';
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    union {
        struct cmsghdr alignment;
        char bytes[CMSG_SPACE(sizeof(int))];
    } ancillary = {0};
    struct msghdr message = {.msg_iov = &iov,
                             .msg_iovlen = 1,
                             .msg_control = ancillary.bytes,
                             .msg_controllen = sizeof(ancillary)};
    struct cmsghdr *control = CMSG_FIRSTHDR(&message);
    control->cmsg_level = SOL_SOCKET;
    control->cmsg_type = SCM_RIGHTS;
    control->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(control), &fd, sizeof(fd));
    if (sendmsg(sockets[0], &message, 0) != 1) {
        perror("card: send DRM descriptor");
        return 1;
    }
    if (close(fd) != 0) {
        perror("card: close sender descriptor");
        return 1;
    }
    close(sockets[0]);

    /* The queued message alone holds the DRM file at fork. */
    pid_t child = fork();
    if (child == 0) {
        memset(ancillary.bytes, 0, sizeof(ancillary));
        if (recvmsg(sockets[1], &message, MSG_CMSG_CLOEXEC) != 1 ||
            (message.msg_flags & MSG_CTRUNC) != 0) {
            dprintf(STDERR_FILENO, "card: recvmsg failed (%d, flags %#x)\n",
                    errno, message.msg_flags);
            _exit(1);
        }
        control = CMSG_FIRSTHDR(&message);
        if (control == NULL || control->cmsg_level != SOL_SOCKET ||
            control->cmsg_type != SCM_RIGHTS ||
            control->cmsg_len != CMSG_LEN(sizeof(int))) {
            dprintf(STDERR_FILENO,
                    "card: no DRM descriptor in ancillary data\n");
            _exit(1);
        }
        memcpy(&fd, CMSG_DATA(control), sizeof(fd));
        struct drm_auth received = {0};
        if (ioctl(fd, DRM_IOCTL_GET_MAGIC, &received) != 0 ||
            received.magic != original.magic) {
            dprintf(STDERR_FILENO,
                    "card: GET_MAGIC returned %u, expected %u (errno %d)\n",
                    received.magic, original.magic, errno);
            _exit(1);
        }
        /* VERSION has nested pointers, which must refer to this process. */
        char name[32] = {0};
        struct drm_version version = {.name = (uintptr_t)name,
                                      .name_len = sizeof(name) - 1};
        if (ioctl(fd, DRM_IOCTL_VERSION, &version) != 0 || name[0] == 0) {
            dprintf(STDERR_FILENO, "card: VERSION callback failed (%d)\n",
                    errno);
            _exit(1);
        }
        _exit(close(fd) != 0);
    }
    close(sockets[1]);
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        puts("card: SCM_RIGHTS lost the DRM open file");
        return 1;
    }
    if (check_close() != 0)
        return 1;
    puts("card: DRM open file survives sender close and cross-process "
         "SCM_RIGHTS");
    return 0;
}
