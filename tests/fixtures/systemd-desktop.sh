#!/bin/sh
set -eu

trap 'systemctl --failed --no-pager; journalctl -b -u plasmalogin.service --no-pager; journalctl -b -p warning --no-pager' EXIT
attempt=0
while [ "$attempt" -lt 60 ]; do
    runtime=$(loginctl show-user plasmalogin --property=RuntimePath --value 2>/dev/null) || runtime=
    if [ -n "$runtime" ] &&
        [ -n "$(find "$runtime" -maxdepth 1 -type s -name 'wayland-*' -print -quit)" ]; then
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
[ "$attempt" -lt 60 ]
echo 'systemd: Plasma login Wayland socket ready'
attempt=0
while [ "$attempt" -lt 20 ]; do
    if curl --fail --silent --noproxy '*' --connect-timeout 1 --max-time 2 \
            http://10.0.2.100:12345/ > /tmp/systemd-network-check; then
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
grep -q 'aether curl response' /tmp/systemd-network-check
attempt=0
while [ "$attempt" -lt 5 ]; do
    timeout 8 nmcli --wait 5 -t -f DEVICE,STATE device status
    timeout 8 nmcli --wait 5 -t -f GENERAL.STATE,IP4.ADDRESS device show en1
    timeout 5 ip -4 address show dev en1 > /tmp/systemd-address-check
    grep -q 'inet ' /tmp/systemd-address-check
    attempt=$((attempt + 1))
    sleep 0.1
done
echo 'systemd: network queries responsive'
systemctl is-active --quiet display-manager.service
systemctl start aether-pipewire-check.service
/bin/sh /systemd-check.sh
trap - EXIT
echo 'systemd: desktop and network ready'
