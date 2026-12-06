#ifndef POSIX_CGROUPFS_H
#define POSIX_CGROUPFS_H

#include "vfs.h"

/* The cgroup2 hierarchy, as far as this system can honour one. */
#define POSIX_CGROUP_IDENTIFIER_BASE (UINT64_C(1) << 43)
/* The tree above is the same wherever the filesystem appears -- there is one
 * hierarchy, and a second mount of it is a second name for the same groups --
 * but a path arriving here is measured against the name the mount was given, so
 * each mount keeps its own. */

/* Create the root of the hierarchy. Called once, before anything is mounted;
 * a second call changes nothing. */
int posix_cgroupfs_init(void);
void posix_cgroupfs_inherit(struct posix_process *process,
                            const struct posix_process *parent);
/* Where a process is in the hierarchy: `/` for one that was never put anywhere,
 * and `/<name>/<name>` for one that was. */
int posix_cgroupfs_path(uint32_t pid, char *path, size_t capacity);
/* Mount the hierarchy at `path`. `origin` is what the mount table will report
 * the mount as, which is the type name the caller asked for -- `cgroup2`. */
int posix_cgroupfs_mount(const char *path,
                         const struct posix_mount_origin *origin);

#endif
