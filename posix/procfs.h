#ifndef POSIX_PROCFS_H
#define POSIX_PROCFS_H

#include "vfs.h"

struct posix_process;
struct posix_description;

/* procfs: the files that are not files. */
#define POSIX_PROC_IDENTIFIER_BASE (UINT64_C(1) << 44)
/* The entries of a process of its own. */
#define POSIX_PROC_PID_BASE (UINT64_C(1) << 45)
#define POSIX_PROC_PID_BITS 4
#define POSIX_PROC_PID_STRIDE (UINT64_C(1) << POSIX_PROC_PID_BITS)
#define POSIX_PROC_PID_MASK UINT64_C(0xffffffff)
#define POSIX_PROC_PID_OFFSET_MASK                                             \
    ((POSIX_PROC_PID_MASK << POSIX_PROC_PID_BITS) | (POSIX_PROC_PID_STRIDE - 1))
/* The descriptors a process holds, which is the one thing under a process that
 * is not a fixed name: /proc/<pid>/fd/<n> is a name whose second half is a
 * number the process chose by opening something. */
#define POSIX_PROC_FD_BASE (UINT64_C(1) << 46)
#define POSIX_PROC_FD_STRIDE ((uint64_t)AETHER_POSIX_FD_LIMIT)
/* The same numbering again for the other file a process has per descriptor:
 * /proc/<pid>/fdinfo/<n>, which says what a descriptor is doing rather than
 * where it leads. */
#define POSIX_PROC_FDINFO_BASE (UINT64_C(1) << 47)
/* Where the filesystem is mounted does not change what is in it, but it does
 * change the names it answers under -- a path is turned into one of its entries
 * by taking off the name the mount was given -- so each mount keeps its own. */

/* Mount procfs at `path`. */
int posix_procfs_init(uint32_t cpu_count);
int posix_procfs_mount(const char *path,
                       const struct posix_mount_origin *origin);

/* Whether an entry of this filesystem is the mount table, which is the one
 * thing here whose content changes for a reason other than a process starting
 * or stopping -- and so the one thing here a program waits to see change. */
bool posix_procfs_mount_table(uint64_t identifier);

/* Resolve a procfs descriptor link owned by the caller. */
int posix_procfs_self_fd(const struct posix_process *requester,
                         uint64_t identifier, struct posix_description **file);

/* Resolve anonymous files for open, or a socket path descriptor for connect. */
int posix_procfs_reopen(const struct posix_process *requester,
                        uint64_t identifier, bool socket,
                        struct posix_description **file);

#endif
