/* The disk filesystem check. */

#define _GNU_SOURCE

#include <aether/syscall.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Where the disk goes is this program's to say. */
#define DISK "/disk"

/* A file the rootfs image ships, so reading it proves bytes came off the disk
 * rather than out of anything this machine put in memory. */
#define SOURCE DISK "/etc/os-release"
#define SOURCE_MARKER "PRETTY_NAME=\"Aether OS\""

/* Written under /var/tmp, which the image already has, so the check never has
 * to create a directory to have somewhere to write. */
#define TARGET DISK "/var/tmp/diskfs.txt"
#define TARGET_SIZE 70000U

/* The program the host put into this check's copy of the image. */
#define PROGRAM DISK "/usr/bin/diskruns.elf"

/* The host verifier regenerates this from the same expression, so the bytes
 * that land on the disk are checked by something that never ran on the guest.
 */
static unsigned char pattern(uint64_t offset) {
    return (unsigned char)(offset * 29U + 7U);
}

/* Why the check stopped, for the log: a run that fails says where. */
static void complain(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

/* The same, with the number that came with it -- an errno or a count. */
static void complain_number(const char *text, long value) {
    char line[160];
    size_t used = strlen(text);
    if (used > sizeof(line) - 24)
        used = sizeof(line) - 24;
    memcpy(line, text, used);
    line[used++] = ' ';
    if (value < 0) {
        line[used++] = '-';
        value = -value;
    }
    char digits[24];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (count != 0)
        line[used++] = digits[--count];
    (void)aether_log_print(AETHER_LOG_INFO, line, used);
}

/* The device node appears only once the virtio driver has published it, and the
 * boot configuration waits for `fs/0` on the bus, which is a separate
 * announcement from the node in /dev. */
static void rest(void) {
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        return;
    for (;;) {
        for (volatile unsigned int spin = 0; spin < 20000; ++spin)
            ;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            return;
        int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000000000LL +
                          (int64_t)(now.tv_nsec - start.tv_nsec);
        if (elapsed >= 20000000LL)
            return;
    }
}

/* Mount the disk, at a place this program picked. */
static int mount_disk(void) {
    int last = 0;
    for (unsigned int attempt = 0; attempt < 500; ++attempt) {
        if (mount("/dev/vda", DISK, "ext2", 0, NULL) == 0)
            return 0;
        last = errno;
        if (last != ENOENT && last != EAGAIN)
            break;
        rest();
    }
    complain_number("diskfs: cannot mount /dev/vda on " DISK "; errno", last);
    return 1;
}

static int open_when_mounted(const char *path) {
    for (unsigned int attempt = 0; attempt < 500; ++attempt) {
        int descriptor = open(path, O_RDONLY);
        if (descriptor >= 0)
            return descriptor;
        rest();
    }
    return -1;
}

static int read_source(void) {
    int descriptor = open_when_mounted(SOURCE);
    if (descriptor < 0) {
        complain_number("diskfs: /disk/etc/os-release never appeared; errno",
                        errno);
        return 1;
    }
    if (readahead(descriptor, 0, 1024 * 1024) != 0 ||
        lseek(descriptor, 0, SEEK_CUR) != 0) {
        (void)close(descriptor);
        complain("diskfs: advisory readahead changed the file position");
        return 1;
    }
    char bytes[256];
    ssize_t count = read(descriptor, bytes, sizeof(bytes) - 1);
    (void)close(descriptor);
    if (count <= 0) {
        complain_number("diskfs: reading the disk's os-release failed; errno",
                        errno);
        return 1;
    }
    bytes[count] = 0;
    if (strstr(bytes, SOURCE_MARKER) == NULL) {
        complain("diskfs: the disk's os-release is not the shipped one");
        return 1;
    }
    return 0;
}

/* Write the whole file through the largest buffer the libc will pass down in
 * one call, so that the server's loop over the transfer limit is what carries
 * it rather than a single request that happens to be small enough. */
static int write_target(void) {
    int descriptor = open(TARGET, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (descriptor < 0) {
        complain("diskfs: cannot create /disk/var/tmp/diskfs.txt");
        return 1;
    }
    unsigned char bytes[65536];
    uint64_t written = 0;
    while (written < TARGET_SIZE) {
        size_t count = TARGET_SIZE - written;
        if (count > sizeof(bytes))
            count = sizeof(bytes);
        for (size_t index = 0; index < count; ++index)
            bytes[index] = pattern(written + index);
        ssize_t moved = write(descriptor, bytes, count);
        if (moved <= 0) {
            (void)close(descriptor);
            complain("diskfs: writing the target file failed");
            return 1;
        }
        written += (uint64_t)moved;
    }
    if (fsync(descriptor) != 0) {
        (void)close(descriptor);
        complain("diskfs: syncing the target file failed");
        return 1;
    }
    if (close(descriptor) != 0) {
        complain("diskfs: closing the target file failed");
        return 1;
    }
    return 0;
}

/* Reopen and read it back: a fresh open is what makes the size come from the
 * filesystem again rather than from what this program believes it wrote. */
static int read_target(void) {
    int descriptor = open(TARGET, O_RDONLY);
    if (descriptor < 0) {
        complain("diskfs: cannot reopen the file that was just written");
        return 1;
    }
    struct stat info;
    if (fstat(descriptor, &info) != 0 || info.st_size != (off_t)TARGET_SIZE) {
        (void)close(descriptor);
        complain("diskfs: the written file is not the size it should be");
        return 1;
    }
    unsigned char bytes[4096];
    uint64_t position = 0;
    while (position < TARGET_SIZE) {
        ssize_t count = read(descriptor, bytes, sizeof(bytes));
        if (count <= 0) {
            (void)close(descriptor);
            complain("diskfs: reading the written file back failed");
            return 1;
        }
        for (ssize_t index = 0; index < count; ++index)
            if (bytes[index] != pattern(position + (uint64_t)index)) {
                (void)close(descriptor);
                complain(
                    "diskfs: the bytes read back are not the ones written");
                return 1;
            }
        position += (uint64_t)count;
    }
    /* A read that names its own position leaves the descriptor where it was,
     * which is what tells it apart from one that follows the descriptor. */
    if (pread(descriptor, bytes, 16, 1234) != 16) {
        (void)close(descriptor);
        complain("diskfs: a positioned read failed");
        return 1;
    }
    for (size_t index = 0; index < 16; ++index)
        if (bytes[index] != pattern(1234 + index)) {
            (void)close(descriptor);
            complain("diskfs: a positioned read returned the wrong bytes");
            return 1;
        }
    if (close(descriptor) != 0) {
        complain("diskfs: closing the reopened file failed");
        return 1;
    }
    return 0;
}

/* Run the program the image holds and nothing else does. */
static int run_disk_program(void) {
    char *const arguments[] = {PROGRAM, NULL};
    execve(PROGRAM, arguments, NULL);
    complain_number("diskfs: cannot run the program on the disk; errno", errno);
    return 1;
}

#define DIRECTORY_ENTRIES 48U

static int read_directory(const char *directory) {
    DIR *stream = opendir(directory);
    if (stream == NULL)
        return 1;
    uint64_t seen = 0;
    unsigned int dots = 0;
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(stream)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0) {
            ++dots;
            continue;
        }
        unsigned int index;
        char tail;
        if (sscanf(entry->d_name, "entry-%u-%*u%c", &index, &tail) != 1 ||
            index >= DIRECTORY_ENTRIES ||
            (seen & (UINT64_C(1) << index)) != 0 || entry->d_type != DT_REG)
            return 1;
        seen |= UINT64_C(1) << index;
    }
    if (errno != 0 || dots != 2 ||
        seen != (UINT64_C(1) << DIRECTORY_ENTRIES) - 1)
        return 1;
    rewinddir(stream);
    errno = 0;
    if (readdir(stream) == NULL || errno != 0 || closedir(stream) != 0)
        return 1;
    return 0;
}

static void *directory_reader(void *argument) {
    return (void *)(intptr_t)read_directory(argument);
}

static int check_directory(void) {
    const char *directory = DISK "/var/tmp/dir-batch";
    if (mkdir(directory, 0755) != 0)
        return 1;
    for (unsigned int index = 0; index < DIRECTORY_ENTRIES; ++index) {
        char path[192];
        snprintf(path, sizeof(path), "%s/entry-%02u-%080u", directory, index,
                 index);
        int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd < 0 || close(fd) != 0)
            return 1;
    }
    if (read_directory(directory) != 0)
        return 1;
    pthread_t readers[3];
    for (size_t index = 0; index < 3; ++index)
        if (pthread_create(&readers[index], NULL, directory_reader,
                           (void *)directory) != 0)
            return 1;
    struct stat status;
    for (unsigned int index = 0; index < 16; ++index)
        if (stat(SOURCE, &status) != 0)
            return 1;
    for (size_t index = 0; index < 3; ++index) {
        void *result;
        if (pthread_join(readers[index], &result) != 0 || result != NULL)
            return 1;
    }
    if (stat(DISK "/missing-directory-entry", &status) != -1 ||
        errno != ENOENT || stat(SOURCE, &status) != 0)
        return 1;
    for (unsigned int index = 0; index < DIRECTORY_ENTRIES; ++index) {
        char path[192];
        snprintf(path, sizeof(path), "%s/entry-%02u-%080u", directory, index,
                 index);
        if (unlink(path) != 0)
            return 1;
    }
    if (rmdir(directory) != 0)
        return 1;
    complain("diskfs: batched directory reads and rewind passed");
    return 0;
}

static int concurrent_positions(void) {
    enum { CHILDREN = 4, RECORDS = 128 };
    const char *path = DISK "/var/tmp/positions";
    uint32_t values[RECORDS];
    for (uint32_t index = 0; index < RECORDS; ++index)
        values[index] = index;
    int file = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (file < 0 || write(file, values, sizeof(values)) != sizeof(values) ||
        lseek(file, 0, SEEK_SET) != 0)
        return 1;
    int results[2];
    if (pipe(results) != 0)
        return 1;
    pid_t children[CHILDREN];
    for (size_t index = 0; index < CHILDREN; ++index) {
        children[index] = fork();
        if (children[index] < 0)
            return 1;
        if (children[index] == 0) {
            close(results[0]);
            for (size_t record = 0; record < RECORDS / CHILDREN; ++record) {
                uint32_t value;
                if (read(file, &value, sizeof(value)) != sizeof(value) ||
                    write(results[1], &value, sizeof(value)) != sizeof(value))
                    _exit(1);
            }
            _exit(0);
        }
    }
    close(results[1]);
    bool seen[RECORDS] = {0};
    for (size_t index = 0; index < RECORDS; ++index) {
        uint32_t value;
        if (read(results[0], &value, sizeof(value)) != sizeof(value) ||
            value >= RECORDS || seen[value])
            return 1;
        seen[value] = true;
    }
    close(results[0]);
    for (size_t index = 0; index < CHILDREN; ++index) {
        int status;
        if (waitpid(children[index], &status, 0) != children[index] ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            return 1;
    }
    close(file);
    file = open(path, O_TRUNC | O_WRONLY);
    if (file < 0)
        return 1;
    close(file);
    for (size_t index = 0; index < CHILDREN; ++index) {
        children[index] = fork();
        if (children[index] < 0)
            return 1;
        if (children[index] == 0) {
            int append = open(path, O_WRONLY | O_APPEND);
            if (append < 0)
                _exit(1);
            for (size_t record = 0; record < RECORDS / CHILDREN; ++record) {
                uint32_t value = index * (RECORDS / CHILDREN) + record;
                if (write(append, &value, sizeof(value)) != sizeof(value))
                    _exit(1);
            }
            _exit(close(append) == 0 ? 0 : 1);
        }
    }
    for (size_t index = 0; index < CHILDREN; ++index) {
        int status;
        if (waitpid(children[index], &status, 0) != children[index] ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            return 1;
    }
    memset(seen, 0, sizeof(seen));
    file = open(path, O_RDONLY);
    if (file < 0 || read(file, values, sizeof(values)) != sizeof(values))
        return 1;
    uint32_t extra;
    if (read(file, &extra, sizeof(extra)) != 0)
        return 1;
    close(file);
    for (size_t index = 0; index < RECORDS; ++index) {
        if (values[index] >= RECORDS || seen[values[index]])
            return 1;
        seen[values[index]] = true;
    }
    if (unlink(path) != 0)
        return 1;
    complain("diskfs: concurrent shared positions and independent append "
             "writers passed");
    return 0;
}

int main(void) {
    if (mount_disk() != 0)
        return 1;
    if (read_source() != 0 || write_target() != 0 || read_target() != 0)
        return 1;
    if (check_directory() != 0) {
        complain_number("diskfs: directory check failed; errno", errno);
        return 1;
    }
    if (concurrent_positions() != 0) {
        complain_number("diskfs: concurrent positions failed; errno", errno);
        return 1;
    }
    const char success[] =
        "diskfs: /disk mounted, read and write through the filesystem passed";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return run_disk_program();
}
