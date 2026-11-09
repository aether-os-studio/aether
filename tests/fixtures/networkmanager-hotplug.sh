#!/bin/bash
# NetworkManager is started with the machine's own adapter; a USB one on a
# network of its own is then plugged in, has to be found and managed, carry
# HTTP, and go away when pulled.
set -u

export PATH=/bin:/usr/bin
export HOME=/root
export TMPDIR=/tmp

fail() {
    echo "networkmanager-hotplug: $1"
    /usr/bin/nmcli -t -f DEVICE,TYPE,STATE device 2>&1 || true
    cat /tmp/networkmanager.log
    exit 1
}

mount -t tmpfs tmpfs /run || fail "cannot mount /run"
mount -t tmpfs tmpfs /var || fail "cannot mount /var"
mkdir -p /run/dbus /run/NetworkManager /run/udev /var/lib/NetworkManager

/usr/bin/dbus-daemon --system --nofork --nopidfile --nosyslog \
    >/tmp/networkmanager-dbus.log 2>&1 &
for ((n=0; n<200; n++)); do
    [ -S /run/dbus/system_bus_socket ] && break
    sleep 0.1
done
[ -S /run/dbus/system_bus_socket ] || fail "D-Bus did not create its socket"

/usr/lib/systemd/systemd-udevd >/tmp/networkmanager-udev.log 2>&1 &
for ((n=0; n<100; n++)); do
    [ -S /run/udev/control ] && break
    sleep 0.1
done
/usr/bin/udevadm trigger --action=add --subsystem-match=net
/usr/bin/udevadm settle --timeout=20 || true

/usr/bin/NetworkManager --no-daemon --debug --log-level=TRACE \
    --log-domains=PLATFORM,IP4,DHCP4,DEVICE >/tmp/networkmanager.log 2>&1 &
for ((n=0; n<300; n++)); do
    [ "$(/usr/bin/nmcli -t -f RUNNING general 2>/dev/null)" = running ] && break
    sleep 0.1
done
[ "$(/usr/bin/nmcli -t -f RUNNING general 2>/dev/null)" = running ] ||
    fail "NetworkManager did not become ready"

# The machine's own adapter is already there; the new one is whichever
# ethernet device appears after the plug.
before=$(/usr/bin/nmcli -t -f DEVICE device 2>/dev/null)
echo "networkmanager-hotplug: plug the adapter in"
device=
for ((n=0; n<300; n++)); do
    while IFS=: read -r name type; do
        [ "$type" = ethernet ] || continue
        known=no
        while IFS= read -r old; do
            [ "$old" = "$name" ] && known=yes
        done <<<"$before"
        [ "$known" = no ] && device=$name
    done <<<"$(/usr/bin/nmcli -t -f DEVICE,TYPE device 2>/dev/null)"
    [ -n "$device" ] && break
    sleep 0.1
done
[ -n "$device" ] || fail "the plugged adapter was not reported"
echo "networkmanager-hotplug: NetworkManager found $device"

# Unmanaged here only if NetworkManager would leave it alone on Linux too.
state=$(/usr/bin/nmcli -t -f GENERAL.STATE device show "$device" 2>&1)
echo "networkmanager-hotplug: $device is $state"
case "$state" in
*unmanaged*) fail "$device was left unmanaged" ;;
esac

/usr/bin/nmcli --wait 25 connection add save no type ethernet \
    ifname "$device" con-name hotplug ipv4.method auto ipv6.method disabled ||
    fail "cannot add a connection for $device"
/usr/bin/nmcli --wait 25 connection up hotplug || fail "$device did not connect"
/usr/bin/nmcli -f IP4 device show "$device"
body=$(/usr/bin/curl --fail --silent --show-error --noproxy '*' \
    --connect-timeout 5 --max-time 10 \
    http://10.0.3.100:12345/aether-networkmanager-hotplug) ||
    fail "HTTP over $device failed"
[ "$body" = "aether curl response" ] || fail "unexpected HTTP body: $body"

echo "networkmanager-hotplug: pull the adapter out"
listed() {
    local line
    while IFS= read -r line; do
        [ "$line" = "$device" ] && return 0
    done <<<"$(/usr/bin/nmcli -t -f DEVICE device 2>/dev/null)"
    return 1
}
for ((n=0; n<200; n++)); do
    listed || break
    sleep 0.1
done
listed && fail "$device stayed after it was pulled out"
[ -e "/sys/class/net/$device" ] && fail "/sys/class/net/$device stayed"

echo "networkmanager-hotplug: a USB adapter plugged in after NetworkManager started was managed, carried HTTP and was removed"
