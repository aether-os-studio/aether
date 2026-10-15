/* `mount`, `umount` and `umount2`.

   There is no mount table in this address space to change: the state server
   owns it, and a program that wants something mounted asks the server. What
   the caller passes is the same as it would be anywhere else -- where the
   mount is, where it goes, what to make -- and the answer is whether the table
   now says that.

   The four strings travel in the request's own region, one after the other,
   each ended by a null, which is what the request carries instead of a
   structure: a path is as long as it is, and a layout with room for the
   longest one of each would be mostly padding. Four is the count because the
   protocol's MOUNT request is defined that way -- source, target, type and
   options -- and the server checks that the region ends exactly one byte past
   the last of them.

   The option bits arrive as Linux's `MS_` values and are translated, because
   the server names the guarantee being asked for rather than carrying Linux's
   numbering across. A flag outside the five the server has is `EINVAL` rather
   than a partial mount: a caller that asked for a mount nothing may write to
   and was given a writable one has been told something false.

   `umount2` is the same request protocol with an unmount operation. The state
   server owns the table and removes the exact mount named by the caller; a
   mount with children is refused until those children have gone.

   Copyright (C) 1996-2026 Free Software Foundation, Inc.
   This file is part of the GNU C Library.

   The GNU C Library is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public
   License as published by the Free Software Foundation; either
   version 2.1 of the License, or (at your option) any later version.

   The GNU C Library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the GNU C Library; if not, see
   <https://www.gnu.org/licenses/>.  */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mount.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* How long a string is, up to the name limit. A string longer than a path can
   be is a name this system has nowhere to put, and the caller is told so
   rather than having it silently cut. */
static size_t measure(const char *text) {
    size_t length = 0;
    if (text == NULL)
        return 0;
    while (length < AETHER_POSIX_PATH_MAX && text[length] != 0)
        ++length;
    return length;
}

/* One mount request, with the four strings packed into the scratch region.
   They are laid end to end with their nulls, which is the layout the server
   reads, and the length sent is where the last of them ends -- the server
   reads exactly that far and refuses a request whose fourth string does not
   end where the request does. So it is the bytes packed and not the region
   the connection happens to hold: `__aether_path_room_request` sends the same
   way, for the same reason. */
static int mount_call(uint32_t operation, const char *source,
                      const char *target, const char *type, uint32_t asked,
                      const char *options) {
    const char *texts[4] = {source, target, type, options};
    size_t lengths[4];
    size_t total = 0;
    for (size_t index = 0; index < 4; ++index) {
        lengths[index] = measure(texts[index]);
        if (lengths[index] == AETHER_POSIX_PATH_MAX)
            return ENAMETOOLONG;
        total += lengths[index] + 1;
    }

    void *address;
    size_t capacity;
    int error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return error;
    if (total > capacity)
        return ENAMETOOLONG;

    char *packed = address;
    size_t used = 0;
    for (size_t index = 0; index < 4; ++index) {
        if (lengths[index] != 0)
            memcpy(packed + used, texts[index], lengths[index]);
        packed[used + lengths[index]] = 0;
        used += lengths[index] + 1;
    }

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_MOUNT,
                                           .arguments = {operation, asked}};
    return __aether_posix_request(&control, __aether_scratch_memory(), used,
                                  NULL, NULL);
}

static int unmount_call(const char *target, uint32_t flags) {
    return mount_call(AETHER_POSIX_MOUNT_UNMOUNT, "", target, "", flags, "");
}

/* Which of the guarantees on a mount a call asked for, as the numbers the
   server names them by. Anything else is a mount this library cannot describe
   honestly, so it is refused here rather than sent on with the part that
   fits. */
static int mount_asked(unsigned long flags, uint32_t *asked) {
    if ((flags & ~(unsigned long)(MS_NOSUID | MS_NODEV | MS_NOEXEC |
                                  MS_STRICTATIME | MS_RDONLY)) != 0)
        return EINVAL;
    *asked = 0;
    *asked |= (flags & MS_NOSUID) != 0 ? AETHER_POSIX_MOUNT_NOSUID : 0;
    *asked |= (flags & MS_NODEV) != 0 ? AETHER_POSIX_MOUNT_NODEV : 0;
    *asked |= (flags & MS_NOEXEC) != 0 ? AETHER_POSIX_MOUNT_NOEXEC : 0;
    *asked |=
        (flags & MS_STRICTATIME) != 0 ? AETHER_POSIX_MOUNT_STRICTATIME : 0;
    *asked |= (flags & MS_RDONLY) != 0 ? AETHER_POSIX_MOUNT_READ_ONLY : 0;
    return 0;
}

/* The propagation flags, which are the ones a call can consist of entirely.
   They say how a mount passes changes on to the mounts below it and up to the
   one above it, which is a question about a tree of mounts. There is one
   namespace here and no mount in it has another for a parent, so every mount
   is already as private as a mount can be and each of these is already true of
   everything: they are answered rather than refused, because the caller is
   asking for something it already has. */
#define AETHER_MOUNT_PROPAGATION_FLAGS                                         \
    (MS_REC | MS_SHARED | MS_PRIVATE | MS_SLAVE | MS_UNBINDABLE)

int mount(const char *source, const char *target, const char *filesystemtype,
          unsigned long int mountflags, const void *data) {
    if (target == NULL)
        return __aether_finish(EFAULT);

    /* A request that the kernel keep quiet about a mount is a request about
       messages rather than about the mount, and there is nowhere here for one
       to be said either way. */
    unsigned long flags = mountflags & ~(unsigned long)MS_SILENT;

    uint32_t operation;
    const char *type = "";
    const char *options = "";
    uint32_t asked = 0;

    if ((flags & ~(unsigned long)AETHER_MOUNT_PROPAGATION_FLAGS) == 0 &&
        (flags & (AETHER_MOUNT_PROPAGATION_FLAGS & ~(unsigned long)MS_REC)) !=
            0 &&
        source == NULL && filesystemtype == NULL && data == NULL)
        return 0;

    if ((flags & MS_MOVE) != 0) {
        if ((flags & ~(unsigned long)MS_MOVE) != 0)
            return __aether_finish(EINVAL);
        operation = AETHER_POSIX_MOUNT_MOVE;
    } else if ((flags & MS_BIND) != 0) {
        /* A bind that is also a remount is not a second mount at the path but
           a change to the one that is already there: it is how a program that
           has just bound something takes the right to write to it away again.
           Linux says so by naming the mount through itself, so there is no
           source here -- a source would be a different mount. */
        if ((flags & MS_REMOUNT) != 0) {
            if (source != NULL || filesystemtype != NULL || data != NULL)
                return __aether_finish(EINVAL);
            int error = mount_asked(
                flags & ~(unsigned long)(MS_BIND | MS_REMOUNT), &asked);
            if (error != 0)
                return __aether_finish(error);
            return __aether_finish(mount_call(AETHER_POSIX_MOUNT_REMOUNT, "",
                                              target, "", asked, ""));
        }
        if ((flags & ~(unsigned long)MS_BIND) != 0)
            return __aether_finish(EINVAL);
        operation = AETHER_POSIX_MOUNT_BIND;
    } else if ((flags & MS_REMOUNT) != 0) {
        /* A remount with no bind in it asks the same thing of the mount that
           is already at the path, which is how the root is made read-only. */
        if (source != NULL || filesystemtype != NULL || data != NULL)
            return __aether_finish(EINVAL);
        int error = mount_asked(flags & ~(unsigned long)MS_REMOUNT, &asked);
        if (error != 0)
            return __aether_finish(error);
        return __aether_finish(
            mount_call(AETHER_POSIX_MOUNT_REMOUNT, "", target, "", asked, ""));
    } else {
        if (filesystemtype == NULL)
            return __aether_finish(EINVAL);
        int error = mount_asked(flags, &asked);
        if (error != 0)
            return __aether_finish(error);
        operation = AETHER_POSIX_MOUNT_NEW;
        type = filesystemtype;
        /* An empty option string is the ordinary way to say there are none. */
        if (data != NULL)
            options = (const char *)data;
    }
    return __aether_finish(
        mount_call(operation, source, target, type, asked, options));
}

int __umount2(const char *target, int flags) {
    if (target == NULL)
        return __aether_finish(EFAULT);
    if ((flags & ~(MNT_DETACH | UMOUNT_NOFOLLOW)) != 0)
        return __aether_finish(EINVAL);
    return __aether_finish(unmount_call(
        target,
        (uint32_t)((flags & MNT_DETACH) != 0 ? AETHER_POSIX_UMOUNT_DETACH : 0) |
            (uint32_t)((flags & UMOUNT_NOFOLLOW) != 0
                           ? AETHER_POSIX_UMOUNT_NOFOLLOW
                           : 0)));
}
libc_hidden_def(__umount2) weak_alias(__umount2, umount2);

int __umount(const char *target) { return __umount2(target, 0); }
weak_alias(__umount, umount);
