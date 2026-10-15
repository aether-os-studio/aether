#!/bin/sh
# What the distribution's shell is asked to do, and the point of asking.
#

set -eu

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

values=(gamma alpha beta)
test "${#values[@]}" = 3
test "$((17 * 19))" = 323
printf '%s\n' "${values[@]}" | sort >/run/bash/sorted
test "$(cat /run/bash/sorted)" = "$(printf 'alpha\nbeta\ngamma')"
test "$(wc -l </run/bash/sorted)" = 3
test "$(stat -c %s /run/bash/sorted)" = 17
echo "bash: coreutils passed"

getopt -o ab: -- -a -b value >/run/bash/options
flock /run/bash/lock /bin/bash -c 'printf locked >/run/bash/locked'
test "$(cat /run/bash/locked)" = locked
echo "bash: util-linux passed"

echo "bash: the script reached its end"
