#!/bin/sh
set -eu

trap 'systemctl --failed --no-pager; cat /run/aether-greeter/session.log; journalctl -b -p warning --no-pager' EXIT
attempt=0
while [ "$attempt" -lt 60 ]; do
    if [ -S /run/aether-greeter/wayland-0 ] &&
        grep -q 'presented first frame' /run/aether-greeter/session.log; then
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
grep -q 'presented first frame' /run/aether-greeter/session.log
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
systemctl is-active --quiet aether-session.service
/bin/sh /systemd-check.sh
cat /run/aether-greeter/session.log
trap - EXIT
echo 'systemd: desktop and network ready'
