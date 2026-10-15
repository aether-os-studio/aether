#!/bin/sh
# Mounting the disk at a place this script picks, and then reading the mount
# table back.

newroot=/mnt2

if [ "$(readlink /etc/mtab)" != "/proc/self/mounts" ]; then
    echo "mounts: /etc/mtab is not a link to /proc/self/mounts"
    exit 1
fi

if [ "$(readlink /proc/mounts)" != "self/mounts" ]; then
    echo "mounts: /proc/mounts is not a link to self/mounts"
    exit 1
fi

# The number /proc/self stands for is the reader's own. Which number that is
# is not this check's business -- it is a different one for every program, and
self=$(readlink /proc/self)
case "$self" in
'' | *[!0-9]*)
    echo "mounts: /proc/self is [$self], which is not a process number"
    exit 1
    ;;
esac

if [ ! -r /proc/self/mounts ]; then
    echo "mounts: the table is not readable through /proc/self"
    exit 1
fi

if ! mount -t ext2 /dev/vda "$newroot"; then
    echo "mounts: mount(8) could not mount /dev/vda at $newroot"
    exit 1
fi

# The mount being on the table is not the same as it being a mount: what is
# under it has to be the disk. The disk has a /usr and the initramfs does not.
if [ ! -d "$newroot/usr" ]; then
    echo "mounts: nothing was mounted at $newroot"
    exit 1
fi

# The brackets are there so a line that came out with the wrong number of
# fields, or with whitespace where a field should be, is visible as such
found=$(findmnt -n -r -o TARGET,SOURCE,FSTYPE "$newroot")
if [ -z "$found" ]; then
    echo "mounts: findmnt reports nothing at $newroot"
    exit 1
fi

echo "mounts: findmnt reports [$found]"
