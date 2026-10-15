#!/bin/sh
# The kernel command line, read back from the root it chose.
#

line=
read -r line < /proc/cmdline

if [ -z "$line" ]; then
    echo "cmdline: /proc/cmdline is empty, so nothing directed this boot"
    exit 1
fi

# Printed for the host to compare against what it passed. The brackets are so
# a line that came out truncated, or with trailing whitespace, is visible as
echo "cmdline: [$line]"

root=
readwrite=
for word in $line; do
    case "$word" in
    root=*) root=${word#root=} ;;
    rw | ro) readwrite=$word ;;
    esac
done

if [ -z "$root" ]; then
    echo "cmdline: the command line names no root="
    exit 1
fi

if [ -z "$readwrite" ]; then
    echo "cmdline: the command line says neither rw nor ro"
    exit 1
fi

# The root mount, as the table has it. A table with nothing on / means the
# handover did not happen and this script is running off the initramfs under a
options=
seen_root=
while read -r source target type flags rest; do
    if [ "$target" = "/" ]; then
        seen_root=yes
        options=$flags
        if [ "$source" != "$root" ]; then
            echo "cmdline: the command line names $root as the root and / is $source"
            exit 1
        fi
    fi
done < /proc/mounts

if [ -z "$seen_root" ]; then
    echo "cmdline: nothing is mounted on /, so the root was never handed over"
    exit 1
fi

case ",$options," in
*",$readwrite,"*) ;;
*)
    echo "cmdline: the command line says $readwrite and / is mounted [$options]"
    exit 1
    ;;
esac

echo "cmdline: the command line named the root that was mounted"
