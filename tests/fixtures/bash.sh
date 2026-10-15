#!/bin/sh
# What the distribution's shell is asked to do, and the point of asking.
#

set -u

echo "bash: the distribution's shell is running"
echo "bash: the PATH it was given is $PATH"

if ! mount -t tmpfs tmpfs /run; then
    echo "bash: mount refused"
    exit 1
fi
echo "bash: mount answered"

if ! mkdir -p /run/bash; then
    echo "bash: mkdir refused"
    exit 1
fi
echo "bash: mkdir answered"

if ! cat /etc/aether/boot.conf >/dev/null; then
    echo "bash: cat refused"
    exit 1
fi
echo "bash: a file was read"

echo "bash: the script reached its end"
