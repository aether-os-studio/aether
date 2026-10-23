#include <aether/syscall.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void say(const char *message) {
    (void)aether_log_print(AETHER_LOG_INFO, message, strlen(message));
}

static void rest(void) {
    struct timespec delay = {.tv_nsec = 10000000};
    (void)nanosleep(&delay, NULL);
}

static int fail(const char *stage) {
    char message[128];
    snprintf(message, sizeof(message), "usb-freeze: %s failed errno=%d", stage,
             errno);
    say(message);
    return 1;
}

int main(void) {
    struct stat device;
    unsigned int attempt;
    for (attempt = 0; attempt < 1500; ++attempt) {
        if (stat("/dev/vda", &device) == 0)
            break;
        rest();
    }
    if (attempt == 1500)
        return fail("device discovery");
    char identity[128] = {0};
    DIR *directory = opendir("/dev/disk/by-id");
    if (directory == NULL)
        return fail("identity directory");
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        if (strlen(entry->d_name) == 32) {
            snprintf(identity, sizeof(identity), "/dev/disk/by-id/%s",
                     entry->d_name);
            break;
        }
    }
    closedir(directory);
    if (identity[0] == 0)
        return fail("identity node");
    for (attempt = 0; attempt < 1500; ++attempt) {
        if (mount(identity, "/store", "ext2", 0, NULL) == 0)
            break;
        if (errno != ENOENT && errno != EAGAIN && errno != EBUSY)
            return fail("mount");
        rest();
    }
    if (attempt == 1500)
        return fail("mount timeout");
    int descriptor = open("/store/payload", O_RDONLY);
    unsigned char bytes[64];
    if (descriptor < 0 ||
        pread(descriptor, bytes, sizeof(bytes), 0) != sizeof(bytes))
        return fail("initial read");
    say("usb-freeze: ready to unplug");
    for (attempt = 0; attempt < 1500; ++attempt) {
        if (stat(identity, &device) < 0 && errno == ENOENT)
            break;
        rest();
    }
    if (attempt == 1500)
        return fail("device withdrawal");
    say("usb-freeze: original device withdrawn");
    pid_t child = fork();
    if (child < 0)
        return fail("fork");
    if (child == 0) {
        struct timespec delay = {.tv_sec = 2};
        nanosleep(&delay, NULL);
        say("usb-freeze: process ran while filesystem frozen");
        _exit(0);
    }
    int64_t began = aether_clock(AETHER_CLOCK_MONOTONIC);
    ssize_t length = pread(descriptor, bytes, sizeof(bytes), 200000);
    int64_t elapsed = aether_clock(AETHER_CLOCK_MONOTONIC) - began;
    if (length != sizeof(bytes) || elapsed < INT64_C(3000000000))
        return fail("frozen read replay");
    for (size_t i = 0; i < sizeof(bytes); ++i)
        if (bytes[i] != (unsigned char)((200000U + i) * 29U + 7U))
            return fail("restored disk contents");
    int status;
    if (waitpid(child, &status, WNOHANG) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
        return fail("independent process");
    for (attempt = 0; attempt < 1500; ++attempt) {
        if (stat(identity, &device) == 0)
            break;
        rest();
    }
    if (attempt == 1500)
        return fail("stable identity after replug");
    close(descriptor);
    say("usb-freeze: original identity restored after another disk; read "
        "replay passed");
    return 0;
}
