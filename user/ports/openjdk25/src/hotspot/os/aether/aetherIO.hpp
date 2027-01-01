// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_AETHERIO_HPP
#define OS_AETHER_AETHERIO_HPP

#include <aether-c.h>
#include <stddef.h>
#include <stdint.h>

// HotSpot uses this signed byte count for transfers and accounting deltas.
using ssize_t = ptrdiff_t;

struct AetherFileInfo {
    uint32_t st_mode;
    int64_t st_size;
    int64_t st_mtime;
};

struct AetherDirectoryEntry {
    const char *d_name;
};

// The shared HotSpot file code uses these flag names. Their values here
// are private to the Aether JVM backend and never cross a kernel boundary.
enum {
    O_RDONLY = AETHER_FILE_READ_ONLY,
    O_WRONLY = AETHER_FILE_WRITE_ONLY,
    O_RDWR = AETHER_FILE_READ_WRITE,
    O_CREAT = AETHER_FILE_CREATE,
    O_TRUNC = AETHER_FILE_TRUNCATE,
    O_EXCL = AETHER_FILE_EXCLUSIVE,
    O_BINARY = 0,
    S_IREAD = 0400,
    S_IWRITE = 0200,
    S_IFMT = 0170000,
    S_IFREG = 0100000,
    S_IFDIR = 0040000
};

extern "C" {
size_t strnlen(const char *text, size_t limit);
char *strdup(const char *text);
char *strtok_r(char *text, const char *delimiters, char **cursor);
int strcasecmp(const char *left, const char *right);
int strncasecmp(const char *left, const char *right, size_t limit);
}

#endif // OS_AETHER_AETHERIO_HPP
