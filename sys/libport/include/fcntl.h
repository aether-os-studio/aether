#pragma once
#include <sys/types.h>
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_ACCMODE 3
#define O_CREAT (1 << 2)
#define O_TRUNC (1 << 3)
#define O_EXCL (1 << 4)
#define O_APPEND (1 << 5)
#define O_NONBLOCK (1 << 6)
#define O_CLOEXEC (1 << 7)
#define O_NOCTTY (1 << 8)
#define O_DIRECTORY (1 << 9)
#define O_NOFOLLOW (1 << 10)
#define O_PATH 010000000
#define O_LARGEFILE 0
#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_DUPFD_CLOEXEC 5
#define FD_CLOEXEC 1
#define AT_FDCWD -100
#define AT_EACCESS 1
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR 0x200
#define AT_SYMLINK_FOLLOW 0x400
#define AT_NO_AUTOMOUNT 0x800
#define AT_STATX_FORCE_SYNC 0x2000
#define AT_STATX_DONT_SYNC 0x4000
#define SYNC_FILE_RANGE_WAIT_BEFORE 1U
#define SYNC_FILE_RANGE_WRITE 2U
#define SYNC_FILE_RANGE_WAIT_AFTER 4U
#define AT_EMPTY_PATH 0x1000
int open(const char *, int, ...);
int openat(int, const char *, int, ...);
int fcntl(int, int, ...);
