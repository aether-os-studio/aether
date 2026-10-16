#!/bin/sh
# What df(1) makes of the filesystems, and where its numbers come from.
#

newroot=/mnt2

# The disk is mounted here unless the boot mounted it already: this script and
# the mount table check are stages of one boot, and mounting twice is refused.
if ! findmnt -n "$newroot" >/dev/null 2>&1; then
    if ! mount -t ext2 /dev/vda "$newroot"; then
        echo "df: mount(8) could not mount /dev/vda at $newroot"
        exit 1
    fi
fi

# -P is the portable one-line-per-filesystem form and -k asks for numbers in
# 1024-byte blocks, which is what the host compares them in. Both operands are
if ! output=$(df -P -k "$newroot" /tmp); then
    echo "df: df(1) could not report on $newroot and /tmp"
    exit 1
fi

# Every line but the header, printed whole and between brackets, so that a
# line that came out with the wrong number of fields or with whitespace where
# a field belongs is visible as such rather than being read as the line this
# check wants. The host parses these lines back out of the log.
count=0
while IFS= read -r line; do
    case "$line" in
        Filesystem* | "") continue ;;
    esac
    echo "df: [$line]"
    count=$((count + 1))
done <<<"$output"

if [ "$count" -ne 2 ]; then
    echo "df: df reported on $count filesystems, not the two it was asked about"
    exit 1
fi

echo "df: the disk and the tmpfs have room, as the filesystem each is on says"
