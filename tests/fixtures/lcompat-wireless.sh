#!/bin/bash
set -eu
export PATH=/bin:/usr/bin
/tests/wifi-radio.elf &
first=$!
second=
listener=
trap 'kill "$first" ${second:+"$second"} ${listener:+"$listener"} 2>/dev/null || true' EXIT
await_radios() {
    local output line found
    for ((attempt=0; attempt<100; attempt++)); do
        output=$(iw dev 2>/dev/null) || { sleep 0.1; continue; }
        devices=()
        while read -r line; do
            case "$line" in "Interface "*) devices+=("${line#Interface }");; esac
        done <<< "$output"
        if (( ${#devices[@]} == $1 )); then return; fi
        sleep 0.1
    done
    echo "expected $1 wireless interfaces; last iw response: $output" >&2
    return 1
}
# Subscribe on a separate socket before triggering. The combined iw scan
# command itself subscribes after the trigger and can miss a fast completion.
scan_count() {
    count=0
    while IFS= read -r line; do
        case "$line" in "$1 "*": scan finished:"*) count=$((count+1));; esac
    done < /tmp/wifi-events
}
scan() {
    local dev=$1 count old
    scan_count "$dev"; old=$count
    for ((attempt=0; attempt<4; attempt++)); do
        iw dev "$dev" scan trigger freq 2412
        for ((tick=0; tick<20; tick++)); do
            scan_count "$dev"
            if ((count>old)); then
                iw dev "$dev" scan dump
                return
            fi
            sleep 0.05
        done
    done
    while IFS= read -r line; do echo "$line"; done < /tmp/wifi-events
    echo "$dev: scan completion missing" >&2
    return 1
}
await_radios 1
original=${devices[0]}
iw dev "$original" info
/tests/wifi-radio.elf --unprivileged iw dev "$original" info
if /tests/wifi-radio.elf --unprivileged iw dev "$original" scan trigger freq 2412; then
    echo "scan succeeded without CAP_NET_ADMIN" >&2
    exit 1
fi
: >/tmp/wifi-events
iw event >/tmp/wifi-events &
listener=$!
/tests/wifi-radio.elf &
second=$!
await_radios 2
for dev in "${devices[@]}"; do
    iw dev "$dev" info
    scan "$dev"
done
iw phy >/dev/null
for dev in "${devices[@]}"; do
    read -r phy < "/sys/class/net/$dev/phy80211/name"
    iw phy "$phy" info >/dev/null
done
# A removed bus can terminate its driver while Linux workers are in flight.
# The surviving provider must still receive its own requests and events.
kill -KILL "$first"
wait "$first" || test "$?" -eq 137
await_radios 1
test "${devices[0]}" != "$original"
scan "${devices[0]}"
kill "$listener"
wait "$listener" || true
kill "$second"
wait "$second"
trap - EXIT
echo 'lcompat: iw enumerated independent radios and completed scans across hot removal'
