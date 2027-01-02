#pragma once
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
typedef intptr_t ssize_t;
typedef int pid_t;
typedef struct port_thread *pthread_t;
typedef unsigned int uid_t, gid_t, mode_t, nlink_t;
typedef int64_t time_t, off_t, blkcnt_t;
typedef uint64_t fsblkcnt_t, fsfilcnt_t;
typedef int64_t clock_t;
typedef long suseconds_t, blksize_t;
typedef uint64_t dev_t, ino_t;
typedef unsigned int id_t;
typedef unsigned int u_int32_t;
typedef unsigned short u_int16_t;
typedef unsigned char u_char;
typedef unsigned short u_short;
typedef unsigned int u_int;
typedef unsigned long u_long;
typedef long long quad_t;
typedef unsigned long long u_quad_t;
