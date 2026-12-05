#!/bin/sh
set -eu
test "$(readlink /proc/1/exe)" = /usr/lib/systemd/systemd
echo 'usb-udev: checking coldplug'
await_lines() {
    for i in $(seq 1 200); do
        if [ -f "$1" ] && [ "$(wc -l < "$1")" -ge "$2" ]; then return 0; fi
        sleep 0.1
    done
    for dev in /sys/bus/usb/devices/*; do
        udevadm info --query=all "$dev" || :
    done
    journalctl -b -u systemd-udevd.service -u 'aether-test-driver@*' --no-pager
    exit 1
}
await_lines /run/usb-starts 1
read -r first < /run/usb-starts
udevadm info --query=property "$first" | grep -Fx 'SYSTEMD_WANTS=aether-test-driver@.service'
udevadm trigger --action=add "$first"
udevadm settle
echo 'usb-udev: ready for removal'
await_lines /run/usb-stops 1
test "$(cat /run/usb-stops)" = "$first"
test ! -e "$first"
echo 'usb-udev: ready for reinsertion'
await_lines /run/usb-starts 2
test "$(wc -l < /run/usb-starts)" -eq 2
test "$(tail -n1 /run/usb-starts)" != "$first"
echo 'usb-udev: systemd PID 1 started separate coldplug and reinserted instances'
