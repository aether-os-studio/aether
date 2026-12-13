#ifndef POSIX_SYSFS_H
#define POSIX_SYSFS_H

#include "vfs.h"

/* sysfs: the filesystem a Linux program looks at to ask the kernel what
 * hardware and what subsystems there are. */
#define POSIX_SYSFS_IDENTIFIER_BASE (UINT64_C(1) << 42)
/* Paths relative to the sysfs root for an evdev node and its input parent. */
#define POSIX_SYSFS_INPUT_PATH_MAX                                             \
    sizeof("devices/virtual/input/input4294967295/event4294967295")
void posix_sysfs_input_path(uint32_t minor, bool event,
                            char path[POSIX_SYSFS_INPUT_PATH_MAX]);
/* ALSA nodes are children of a card, whose change event marks enumeration done.
 */
void posix_sysfs_sound_path(uint32_t minor, const char *device, char *path,
                            size_t capacity);
/* Where the filesystem is mounted changes the names it answers under -- a path
 * is turned into one of its entries by taking off the name the mount was given
 * -- so each mount carries its own set of them. */

/* Mount sysfs at `path`. `origin` is what the table will report the mount as;
 * `NULL` takes the name the filesystem calls itself. */
int posix_sysfs_network_path(uint32_t index, char *path, size_t capacity);
/* Rebuild the network entries on the next look, for a link that came. */
void posix_sysfs_network_changed(void);
void posix_sysfs_active_vt_changed(void);
/* Remove a link's entries, answering the device path it had. */
int posix_sysfs_network_forget(const char *name, char *path, size_t capacity);
int posix_sysfs_mount(const char *path,
                      const struct posix_mount_origin *origin);

#endif
