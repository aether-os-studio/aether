#!/bin/sh
# A message bus, a client, and a question the bus answers from what it knows
# rather than from what the client said.
# if it works -- which is the point of running a real bus instead of a program
# written for the occasion.
#

set -u

export HOME=/root
export PATH=/bin:/usr/bin

if [ "${1:-}" = "--inside" ]; then
    echo "dbus: asking a session bus for its own connection"

    names=$(dbus-send --print-reply \
        --dest=org.freedesktop.DBus / org.freedesktop.DBus.ListNames 2>&1)
    status=$?
    if [ "$status" -ne 0 ]; then
        echo "dbus: dbus-send failed with status $status"
        echo "$names"
        exit 1
    fi

    case "$names" in
    *org.freedesktop.DBus*)
        ;;
    *)
        echo "dbus: the bus did not name itself among its connections"
        echo "$names"
        exit 1
        ;;
    esac

    # The bus is up and answering; now the question it has to ask the system
    # for. The name is trimmed out of the reply with the shell's own string
    reply=$(dbus-send --print-reply \
        --dest=org.freedesktop.DBus / \
        org.freedesktop.DBus.GetConnectionUnixProcessID \
        string:org.freedesktop.DBus 2>&1)
    status=$?
    if [ "$status" -ne 0 ]; then
        echo "dbus: asking for the connection's process failed with status $status"
        echo "$reply"
        exit 1
    fi

    pid=${reply##*uint32 }
    pid=${pid%%[!0-9]*}
    if [ -z "$pid" ] || [ "$pid" -le 1 ]; then
        echo "dbus: the bus did not name the process on the other end"
        echo "$reply"
        exit 1
    fi

    if [ ! -d "/proc/$pid" ]; then
        echo "dbus: the bus named process $pid, which is not on this machine"
        echo "$reply"
        exit 1
    fi

    echo "dbus: a session bus answered and named process $pid"
    exit 0
fi

if [ ! -d /proc ]; then
    echo "dbus: /proc is not mounted, so nothing can be looked up"
    exit 1
fi

echo "dbus: starting a session bus"
dbus-run-session -- /bin/bash /dbus.sh --inside
status=$?
if [ "$status" -ne 0 ]; then
    echo "dbus: dbus-run-session failed with status $status"
    exit 1
fi

exit 0
