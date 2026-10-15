#!/bin/bash
set -u

export PATH=/bin:/usr/bin
export HOME=/root
export TMPDIR=/tmp

if ! mount -t tmpfs tmpfs /run; then
    echo "networkmanager: cannot mount /run"
    exit 1
fi
if ! mount -t tmpfs tmpfs /var; then
    echo "networkmanager: cannot mount /var"
    exit 1
fi
mkdir -p /run/dbus /run/NetworkManager /run/udev
mkdir -p /var/lib/NetworkManager

dbus_log=/tmp/networkmanager-dbus.log
nm_log=/tmp/networkmanager.log

/usr/bin/dbus-daemon --system --nofork --nopidfile --nosyslog \
    >"$dbus_log" 2>&1 &
dbus_pid=$!

ready=no
n=0
while [ "$n" -lt 200 ]; do
    if [ -S /run/dbus/system_bus_socket ]; then
        ready=yes
        break
    fi
    sleep 0.1
    n=$((n + 1))
done
if [ "$ready" != yes ]; then
    echo "networkmanager: D-Bus did not create its system socket"
    cat "$dbus_log"
    kill "$dbus_pid" 2>/dev/null || true
    exit 1
fi

/usr/lib/systemd/systemd-udevd --debug >/tmp/networkmanager-udev.log 2>&1 &
udev_pid=$!
for ((n=0; n<100; n++)); do
    [ -S /run/udev/control ] && break
    sleep 0.1
done
/usr/bin/udevadm trigger --action=add --subsystem-match=net
/usr/bin/udevadm settle --timeout=20 || true

/usr/bin/NetworkManager --no-daemon --debug --log-level=TRACE --log-domains=PLATFORM,IP4,DHCP4,DEVICE,DNS >"$nm_log" 2>&1 &
nm_pid=$!

running=no
n=0
while [ "$n" -lt 300 ]; do
    state=$(/usr/bin/nmcli -t -f RUNNING general 2>/dev/null || true)
    case "$state" in
    running)
        running=yes
        break
        ;;
    esac
    sleep 0.1
    n=$((n + 1))
done
if [ "$running" != yes ]; then
    echo "networkmanager: NetworkManager did not become ready"
    cat "$nm_log"
    kill "$nm_pid" 2>/dev/null || true
    kill "$dbus_pid" 2>/dev/null || true
    exit 1
fi

devices=$(/usr/bin/nmcli -t -f DEVICE,TYPE,STATE device 2>&1 || true)
n=0
while [ "$n" -lt 100 ]; do
    case "$devices" in
    *:ethernet:*) break ;;
    esac
    sleep 0.1
    n=$((n + 1))
    devices=$(/usr/bin/nmcli -t -f DEVICE,TYPE,STATE device 2>&1 || true)
done
case "$devices" in
*en1:ethernet:*) ;;
*)
    echo "networkmanager: en1 was not reported by NetworkManager"
    printf '%s\n' "$devices"
    cat "$nm_log"
    kill "$nm_pid" 2>/dev/null || true
    kill "$dbus_pid" 2>/dev/null || true
    exit 1
    ;;
esac

printf '%s\n' "$devices"
/usr/bin/nmcli -f GENERAL device show en1
/usr/bin/nmcli device set en1 managed yes || exit 1
/usr/bin/nmcli --wait 25 connection add save no type ethernet ifname en1 con-name aether-check ipv4.method auto ipv6.method disabled || exit 1
/usr/bin/nmcli --wait 25 connection up aether-check || { cat "$nm_log"; exit 1; }
/usr/bin/nmcli device show en1
cat /etc/resolv.conf
/usr/bin/udevadm info --query=all /sys/class/net/en1
cat /tmp/networkmanager-udev.log
cat "$nm_log"
body=$(/usr/bin/curl --fail --silent --show-error --noproxy '*' \
    --connect-timeout 5 --max-time 10 \
    http://10.0.2.100:12345/aether-networkmanager-live) || exit 1
[ "$body" = "aether curl response" ] || exit 1

kill "$udev_pid" 2>/dev/null || true
kill "$nm_pid" 2>/dev/null || true
kill "$dbus_pid" 2>/dev/null || true
wait "$nm_pid" 2>/dev/null || true
wait "$dbus_pid" 2>/dev/null || true
echo "networkmanager: NetworkManager, D-Bus and HTTP passed"
