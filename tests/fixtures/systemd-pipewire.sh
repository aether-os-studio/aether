#!/bin/sh
set -eu

trap 'set +e; systemctl --user status pipewire.service wireplumber.service --no-pager; journalctl --user -b -u pipewire.service -u wireplumber.service --no-pager' EXIT

test "$(id -u)" = 1000
systemctl --user start pipewire.socket pipewire-pulse.socket
if ! systemctl --user start wireplumber.service; then
    systemctl --user status wireplumber.service --no-pager
    journalctl --user -b -u wireplumber.service --no-pager
    exit 1
fi
sleep 1
pipewire_pid=$(systemctl --user show pipewire.service --property=MainPID --value)
/tests/realtime.elf --process "$pipewire_pid" 88
echo 'systemd: PipeWire realtime scheduling passed'
if [ "${1-}" = --realtime-only ]; then
    trap - EXIT
    exit 0
fi
attempt=0
while [ "$attempt" -lt 20 ]; do
    timeout 10 wpctl status --name > /tmp/pipewire-status
    if grep -q 'alsa_output' /tmp/pipewire-status; then
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
cat /tmp/pipewire-status
[ "$attempt" -lt 20 ]
/tests/alsa-lib.elf --samples > /tmp/pipewire-tone.raw
timeout 30 pw-cat --playback --raw --rate 48000 --channels 2 --format s16 \
    /tmp/pipewire-tone.raw
echo 'systemd: PipeWire ALSA playback passed'
trap - EXIT
