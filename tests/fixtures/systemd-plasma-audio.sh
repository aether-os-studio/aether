#!/bin/sh
set -eu
trap 'set +e; systemctl --user status plasma-plasmashell.service pipewire.service pipewire-pulse.service --no-pager; journalctl --user -b -u pipewire.service -u pipewire-pulse.service --no-pager; cat /home/void/.local/share/plasmalogin/wayland-session.log' EXIT

attempt=0
while [ "$attempt" -lt 90 ]; do
    if systemctl --user is-active --quiet plasma-plasmashell.service &&
       systemctl --user is-active --quiet plasma-workspace.target; then
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
[ "$attempt" -lt 90 ]
systemctl --user show plasma-plasmashell.service --property=MainPID
echo 'systemd: Plasma desktop session ready'
/bin/sh /systemd-pipewire.sh
timeout 10 pactl info
pulse_pid=$(systemctl --user show pipewire-pulse.service --property=MainPID --value)
/tests/realtime.elf --process "$pulse_pid" 83
sleep 1
timeout 30 pacat --playback --raw --rate=48000 --channels=2 --format=s16le \
    /tmp/pipewire-tone.raw
echo 'systemd: Pulse playback passed'
sleep 1
sink_index=$(pactl list short sinks | awk 'NR == 1 { print $1 }')
test -n "$sink_index"
mkdir -p /tmp/plasma-audio-config /tmp/plasma-audio-data/sounds/aether-test/stereo
cat > /tmp/plasma-audio-config/kdeglobals <<'EOF'
[Sounds]
Theme=aether-test
EOF
cat > /tmp/plasma-audio-data/sounds/aether-test/index.theme <<'EOF'
[Sound Theme]
Name=Aether audio test
Directories=stereo
[stereo]
OutputProfile=stereo
EOF
/tests/alsa-lib.elf --wav-samples > \
    /tmp/plasma-audio-data/sounds/aether-test/stereo/audio-volume-change.wav
sed "s/@SINK_INDEX@/$sink_index/" /plasma-audio.qml > /tmp/plasma-audio.qml
XDG_CONFIG_HOME=/tmp/plasma-audio-config XDG_DATA_HOME=/tmp/plasma-audio-data \
    QT_QPA_PLATFORM=offscreen QT_FORCE_STDERR_LOGGING=1 \
    timeout 15 /usr/lib/qt6/bin/qml -f /tmp/plasma-audio.qml
echo 'systemd: Plasma PipeWire audio passed'
trap - EXIT
