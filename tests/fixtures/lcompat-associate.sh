#!/bin/bash
set -eu
export PATH=/bin:/usr/bin
/tests/wifi-radio.elf --pair &
radio=$!
ap_pid= sta_pid=
trap 'kill ${sta_pid:+"$sta_pid"} ${ap_pid:+"$ap_pid"} "$radio" 2>/dev/null || true' EXIT
for ((i=0;i<100;i++)); do
    devs=()
    while read -r line; do
        case "$line" in "Interface "*) devs+=("${line#Interface }");; esac
    done <<< "$(iw dev 2>/dev/null || true)"
    (( ${#devs[@]} == 2 )) && break
    sleep 0.1
done
test "${#devs[@]}" -eq 2
ap=${devs[0]} sta=${devs[1]}
write_config() {
    local mode=$1
    printf '%s\n' 'ctrl_interface=/tmp/wpa' 'p2p_disabled=1' 'network={' 'ssid="aether-association-test"' "mode=$mode" 'key_mgmt=WPA-PSK' 'proto=RSN' 'pairwise=CCMP' 'group=CCMP' 'psk="simulated-radio-test"' 'frequency=2412' '}'
}
show_log() {
    while IFS= read -r line; do echo "$line"; done < "$1"
}
await_event() {
    local pid=$1 log=$2 event=$3 line
    for ((attempt=0;attempt<150;attempt++)); do
        while IFS= read -r line; do
            case "$line" in *"$event"*) return 0;; esac
        done < "$log"
        kill -0 "$pid" || break
        sleep 0.1
    done
    echo "timed out waiting for $event in $log" >&2
    show_log "$log" >&2
    return 1
}
write_config 2 >/tmp/ap.conf
write_config 0 >/tmp/sta.conf
: > /tmp/ap.log
: > /tmp/sta.log
wpa_supplicant -D nl80211 -i "$ap" -c /tmp/ap.conf >/tmp/ap.log 2>&1 &
ap_pid=$!
await_event "$ap_pid" /tmp/ap.log AP-ENABLED
wpa_supplicant -D nl80211 -i "$sta" -c /tmp/sta.conf >/tmp/sta.log 2>&1 &
sta_pid=$!
await_event "$sta_pid" /tmp/sta.log CTRL-EVENT-CONNECTED
await_event "$ap_pid" /tmp/ap.log AP-STA-CONNECTED
clients=/tmp/wireless-association-control-clients
busybox mkdir -p "$clients"
status=$(wpa_cli -p /tmp/wpa -s "$clients" -i "$sta" status) || {
    echo "$status" >&2
    show_log /tmp/sta.log >&2
    exit 1
}
case "$status" in
    *wpa_state=COMPLETED*) echo 'wpa_cli: station reports COMPLETED';;
    *) echo "$status" >&2; exit 1;;
esac
iw dev "$sta" link
busybox ip addr add 192.0.2.1/24 dev "$ap"
busybox ip addr add 192.0.2.2/24 dev "$sta"
busybox arping -I "$sta" -s 192.0.2.2 -c 3 -w 5 192.0.2.1
kill "$sta_pid" "$ap_pid"
wait "$sta_pid" || true
wait "$ap_pid" || true
kill "$radio"
wait "$radio"
trap - EXIT
echo 'lcompat: WPA2 station associated with a simulated access point'
