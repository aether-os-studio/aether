#!/bin/sh
set -eu

trap 'systemctl --failed --no-pager; journalctl -b -u shadow.service --no-pager; journalctl -b -p warning --no-pager' EXIT
systemctl start shadow.service
for unit in dbus.service systemd-journald.service systemd-udevd.service \
    systemd-logind.service systemd-user-sessions.service NetworkManager.service; do
    systemctl is-active --quiet "$unit"
done
failed=$(systemctl --failed --no-legend --plain --no-pager)
if [ -n "$failed" ]; then
    printf '%s\n' "$failed"
    exit 1
fi
logger --tag aether-boot-check 'aether systemd journal check'
for attempt in $(seq 1 20); do
    if journalctl -b -t aether-boot-check --no-pager --output=cat | \
        grep -q 'aether systemd journal check'; then
        break
    fi
    sleep 0.1
done
journalctl -b -t aether-boot-check --no-pager --output=cat | \
    grep 'aether systemd journal check'
journalctl --list-catalog --no-pager | grep -Eq '^[0-9a-f]{32} '
for attempt in $(seq 1 50); do
    if systemd-analyze time 2>/dev/null; then
        break
    fi
    sleep 0.1
done
systemd-analyze time
systemd-analyze blame --no-pager
systemd-analyze critical-chain --no-pager
/bin/sh /systemd-sudo.sh
echo 'systemd: core services active; no failed units'
