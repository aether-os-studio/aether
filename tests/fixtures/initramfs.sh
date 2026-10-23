#!/bin/sh
set -eu

for program in /sbin/init.elf /sbin/ambus.elf /sbin/posix.elf \
    /drivers/dtb.elf /drivers/console.elf /drivers/xhci.elf /drivers/blockserver.elf \
    /drivers/netserver.elf /drivers/display.elf /drivers/fbcon.elf /drivers/ps2.elf; do
    test -s "$program"
done
test -r /proc/cmdline
mount -t tmpfs tmpfs /run
mkdir -p /run/recovery
printf 'initramfs-recovery\n' >/run/recovery/source
cp /run/recovery/source /run/recovery/copy
mv /run/recovery/copy /run/recovery/moved
cat /run/recovery/moved >/run/recovery/read
IFS= read -r value </run/recovery/read
test "$value" = initramfs-recovery
ls /run/recovery
rm /run/recovery/source /run/recovery/moved /run/recovery/read
sleep 0.01
umount /run
switch_root --help >/dev/null 2>&1
# Exercise hardware COW faults and repeated exec while the native servers stay
# alive. Use explicit PIDs so a failed child cannot be hidden by a bare wait.
for round in 1 2 3 4; do
    /bin/busybox sh -c 'value=child; /bin/busybox true; test "$value" = child' &
    first=$!
    /bin/busybox sh -c 'value=other; /bin/busybox true; test "$value" = other' &
    second=$!
    wait "$first"
    wait "$second"
done
while IFS= read -r line; do
    case "$line" in MemTotal:*|MemFree:*|MemAvailable:*) echo "initramfs: $line";; esac
done </proc/meminfo
echo 'initramfs: native services and recovery tools passed'
