#!/bin/sh
set -eu
test ! -e /tests/boot-init
test -r /etc/os-release
test -r /proc/cmdline
test -c /dev/console
echo 'initramfs: switch_root reached the disk root'
