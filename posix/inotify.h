#ifndef POSIX_INOTIFY_H
#define POSIX_INOTIFY_H

#include "state.h"

/* Watching names for what happens to them. */

/* How many instances one system may have, and how many names may be watched
 * across all of them, is what its programs are doing rather than a number in
 * this file: both live in pools that grow as they run dry, so a supervisor
 * watching another unit is not a watch the binary did not leave room for. */

/* What a request that made an instance is answered with. */
int posix_inotify_create(struct posix_process *process, uint32_t status,
                         uint32_t flags, uint32_t *descriptor);

/* The instance a descriptor names, or NULL when the number is not one of ours,
 * is not open, or is something else entirely. */
struct posix_inotify *
posix_inotify_instance(const struct posix_process *process,
                       uint64_t descriptor);
/* Give back an instance a lookup handed out. */
void posix_inotify_release(struct posix_inotify *instance);
/* Watch a name. */
int posix_inotify_watch(struct posix_inotify *instance, const char *path,
                        uint32_t mask, uint32_t *number);
/* Stop watching one. */
int posix_inotify_forget(struct posix_inotify *instance, uint64_t number);

/* Say that something happened to a name, and let whoever is watching hear it.
 */
void posix_inotify_notify(const char *path, bool directory, uint32_t self,
                          uint32_t parent);

#endif
