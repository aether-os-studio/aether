#!/bin/sh
# The timers a program makes for itself, from the end a user is at.
#

/tests/timer.elf || exit 1

said=$(timeout 0.2 sleep 5 2>&1)
status=$?

if [ "$status" != 124 ]; then
    echo "timer: timeout answered $status for a sleep it was to interrupt"
    exit 1
fi

if [ -n "$said" ]; then
    echo "timer: timeout said: $said"
    exit 1
fi

echo "timer: timeout stopped a program it was told to stop"
