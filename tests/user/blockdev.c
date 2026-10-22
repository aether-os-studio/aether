/* The block device node check. */

#include <aether/syscall.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DISK_NODE "/dev/vda"
#define MEMORY_NODE "/dev/null"

/* Where the superblock of an ext2 volume is, what it starts with, and the label
 * the image this check boots was made with -- see `user/tools/mkimage.py`,
 * which passes `-L aether-root` to mkfs. */
#define SUPERBLOCK_OFFSET 1024
#define SUPERBLOCK_SIZE 1024
#define SUPERBLOCK_MAGIC 56
#define SUPERBLOCK_LABEL 120
#define SUPERBLOCK_LABEL_LENGTH 16
#define EXT2_MAGIC 0xEF53
#define DISK_LABEL "aether-root"

/* The numbers the two nodes have to report, in the encoding a program sees. */
#define DISK_NUMBER 0x800u
#define MEMORY_NUMBER 0x103u

static void complain(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

/* The node only exists once the state server has found the driver on the bus
 * and published it, which happens some time after this program is started. */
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

static int look(const char *path, struct stat *info) {
    for (unsigned int attempt = 0; attempt < 500; ++attempt) {
        if (stat(path, info) == 0)
            return 0;
        rest();
    }
    return -1;
}

/* A node is what it says it is when the type matches and the number does. */
static int node_is(const char *path, mode_t expected_mode, uint64_t expected,
                   const char *problem) {
    struct stat info;
    if (look(path, &info) != 0 || (info.st_mode & S_IFMT) != expected_mode ||
        (uint64_t)info.st_rdev != expected) {
        complain(problem);
        return 1;
    }
    return 0;
}

/* A node is also a name in the directory it lives in. */
static int listed(void) {
    DIR *directory = opendir("/dev");
    if (directory == NULL) {
        complain("blockdev: /dev cannot be listed");
        return 1;
    }
    bool found = false;
    for (unsigned int count = 0; count < 64 && !found; ++count) {
        struct dirent *entry = readdir(directory);
        if (entry == NULL)
            break;
        found = strcmp(entry->d_name, "vda") == 0;
    }
    (void)closedir(directory);
    if (!found) {
        complain("blockdev: /dev does not list the disk");
        return 1;
    }
    return 0;
}

/* The size a device node reports has to be the size of the device and not just
 * a number: the last sector it names is read here, and a size that pointed past
 * the end of the disk would come back short. */
static int size_is_real(void) {
    struct stat info;
    if (look(DISK_NODE, &info) != 0 || info.st_size <= 0 ||
        (info.st_size % 512) != 0) {
        complain("blockdev: /dev/vda does not report a size in whole sectors");
        return 1;
    }
    int descriptor = open(DISK_NODE, O_RDONLY);
    if (descriptor < 0) {
        complain("blockdev: /dev/vda cannot be opened");
        return 1;
    }
    unsigned char sector[512];
    ssize_t count =
        pread(descriptor, sector, sizeof(sector), info.st_size - 512);
    (void)close(descriptor);
    if (count != (ssize_t)sizeof(sector)) {
        complain("blockdev: the size /dev/vda reports is not the size it has");
        return 1;
    }
    return 0;
}

static int read_the_disk(void) {
    int descriptor = open(DISK_NODE, O_RDONLY);
    if (descriptor < 0) {
        complain("blockdev: /dev/vda cannot be opened");
        return 1;
    }
    unsigned char block[SUPERBLOCK_SIZE];
    ssize_t count = pread(descriptor, block, sizeof(block), SUPERBLOCK_OFFSET);
    (void)close(descriptor);
    if (count != (ssize_t)sizeof(block)) {
        complain("blockdev: /dev/vda did not return a superblock");
        return 1;
    }
    uint32_t magic = (uint32_t)block[SUPERBLOCK_MAGIC] |
                     ((uint32_t)block[SUPERBLOCK_MAGIC + 1] << 8);
    if (magic != EXT2_MAGIC) {
        complain("blockdev: /dev/vda does not hold an ext2 filesystem");
        return 1;
    }
    const char label[SUPERBLOCK_LABEL_LENGTH] = DISK_LABEL;
    if (memcmp(block + SUPERBLOCK_LABEL, label, sizeof(label)) != 0) {
        complain("blockdev: /dev/vda holds a filesystem that is not this disk");
        return 1;
    }
    return 0;
}

/* Preserve the last sector byte for byte while exercising both transfer
 * paths: a whole-sector handle handoff, then an unaligned read-modify-write. */
static int write_back_same_bytes(void) {
    struct stat info;
    int descriptor = open(DISK_NODE, O_RDWR);
    if (descriptor < 0 || fstat(descriptor, &info) != 0 || info.st_size < 512) {
        complain("blockdev: /dev/vda cannot be opened for a safe write test");
        if (descriptor >= 0)
            (void)close(descriptor);
        return 1;
    }
    unsigned char original[512];
    unsigned char verify[512];
    off_t position = info.st_size - (off_t)sizeof(original);
    if (pread(descriptor, original, sizeof(original), position) !=
            (ssize_t)sizeof(original) ||
        pwrite(descriptor, original, sizeof(original), position) !=
            (ssize_t)sizeof(original) ||
        pread(descriptor, verify, sizeof(verify), position) !=
            (ssize_t)sizeof(verify) ||
        memcmp(original, verify, sizeof(original)) != 0) {
        complain(
            "blockdev: whole-sector write did not preserve the last sector");
        (void)close(descriptor);
        return 1;
    }
    if (pwrite(descriptor, original + 137, 37, position + 137) != 37 ||
        pread(descriptor, verify, sizeof(verify), position) !=
            (ssize_t)sizeof(verify) ||
        memcmp(original, verify, sizeof(original)) != 0) {
        complain(
            "blockdev: partial-sector write did not preserve its neighbours");
        (void)close(descriptor);
        return 1;
    }
    (void)close(descriptor);
    return 0;
}

int main(void) {
    if (node_is(DISK_NODE, S_IFBLK, DISK_NUMBER,
                "blockdev: /dev/vda is not a block device with its own "
                "number") != 0)
        return 1;
    if (node_is(MEMORY_NODE, S_IFCHR, MEMORY_NUMBER,
                "blockdev: /dev/null is not a character device with its own "
                "number") != 0)
        return 1;
    if (listed() != 0)
        return 1;
    if (size_is_real() != 0)
        return 1;
    if (read_the_disk() != 0)
        return 1;
    if (write_back_same_bytes() != 0)
        return 1;
    const char success[] =
        "blockdev: the disk is published as a block device node and reads as "
        "the disk";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return 0;
}
