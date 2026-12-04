#!/bin/sh
set -eu
if [ "${AETHER_NETWORK_BENCH:-0}" = 1 ]; then
    /tests/curlwait.elf 30
    /usr/bin/iperf3 --version
    /usr/bin/iperf3 -6 -s --one-off -B ::1 -p 5202 --forceflush &
    iperf_server=$!
    trap 'kill "$iperf_server" 2>/dev/null || true; wait "$iperf_server" 2>/dev/null || true' EXIT
    echo "iperf: IPv6 listener"
    for attempt in 1 2 3 4 5; do
        if /usr/bin/iperf3 -6 -c ::1 -p 5202 -t 3 -O 1 -i 0 -f m; then
            break
        fi
        [ "$attempt" -lt 5 ] || exit 1
    done
    wait "$iperf_server"
    trap - EXIT
    for direction in forward reverse; do
        reverse=
        [ "$direction" != reverse ] || reverse=-R
        echo "iperf: TCP $direction"
        /usr/bin/iperf3 -4 -c 10.0.2.2 -t 5 -O 1 -i 0 -f m $reverse
        echo "iperf: UDP $direction"
        /usr/bin/iperf3 -4 -c 10.0.2.2 -u -b 50M -l 1400 -t 5 -O 1 -i 0 -f m $reverse
    done
    echo "iperf: TCP and UDP passed"
    exit 0
fi
/tests/network.elf || exit 1
echo "network: loopback, rtnetlink and virtio-net passed"
