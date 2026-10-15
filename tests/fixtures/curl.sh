#!/bin/bash
set -eu

# Wait for the DHCP client and route server before opening the guestfwd
# endpoint.  This is kept outside curl so a connection refusal is not confused
/tests/curlwait.elf

# Resolve through a deterministic DNS peer; curl must use getaddrinfo rather
# than bypassing it with a numeric URL or --resolve.
coproc DNS { exec /tests/dns.elf; }
dns_pid=$DNS_PID
trap 'kill "$dns_pid" 2>/dev/null || true' EXIT
read -r ready <&"${DNS[0]}"
[ "$ready" = "dns: ready" ]
body=$(curl --fail --silent --show-error --noproxy '*' \
    --connect-timeout 10 --max-time 20 \
    http://aether.test:12345/aether-curl)
[ "$body" = "aether curl response" ]
ping -4 -n -c 2 -W 3 127.0.0.1
ping -6 -n -c 2 -W 3 ::1
ping -4 -n -C -e 23456 -t 64 -c 2 -W 3 10.0.2.2
echo "curl: HTTP client passed"
