#!/bin/sh
echo 'initramfs: shell entered'
IFS= read -r cmdline </proc/cmdline || :
printf 'initramfs: command line read: %s\n' "$cmdline"
exec /bin/sh /tests/boot-init /bin/sh /tests/initramfs.sh
