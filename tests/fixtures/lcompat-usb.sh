#!/bin/sh
set -eu
test "$(readlink /proc/1/exe)" = /usr/lib/systemd/systemd
await_device() {
    for tick in $(seq 1 200); do
        if [ -e /run/driver.log ] && [ "$(grep -c 'New USB device found, idVendor=0627, idProduct=0001' /run/driver.log || :)" -ge "$1" ]; then
            return
        fi
        sleep 0.1
    done
    cat /run/driver.log || :
    systemctl list-units --all 'rtw88@*' --no-pager
    exit 1
}
device_unit() {
    for path in /sys/bus/usb/devices/*; do
        if [ -e "$path/aether_endpoint" ]; then
            systemd-escape --path --template=rtw88@.service "$(readlink -f "$path")"
            return
        fi
    done
    return 1
}
await_device 1
first=$(device_unit)
first_pid=$(systemctl show -p MainPID --value "$first")
test "$first_pid" -gt 0
echo 'usb-udev: ready for removal'
for tick in $(seq 1 100); do
    test ! -d "/proc/$first_pid" && break
    sleep 0.1
done
test ! -d "/proc/$first_pid"
systemctl is-failed --quiet "$first" && exit 1
echo 'usb-udev: ready for reinsertion'
await_device 2
second=$(device_unit)
test "$second" != "$first"
pid=$(systemctl show -p MainPID --value "$second")
test "$pid" -gt 0
test "$pid" != "$first_pid"
echo 'lcompat: USB descriptors read through xHCI on coldplug and reinsertion'
