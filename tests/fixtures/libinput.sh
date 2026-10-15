#!/bin/sh
# Find the machine's keyboard and mouse the way a compositor finds them.
#

set -u

export PATH=/bin:/usr/bin
export HOME=/root

# Print a file a line at a time, with a marker on each line so that what the
# shell says about the machine cannot be read as what a program in the guest
dump_file() {
    echo "libinput: --- $1"
    while IFS= read -r line; do
        echo "libinput: | $line"
    done < "$1"
}

# /run is where a runtime system keeps what describes the machine it is on:
# the daemon's control socket, and the database the library reads. The archive
if ! mount -t tmpfs tmpfs /run; then
    echo "libinput: cannot mount a tmpfs on /run"
    exit 1
fi
if ! mkdir -p /run/udev; then
    echo "libinput: cannot make /run/udev"
    exit 1
fi

# The daemon's log is kept rather than printed, because it is long and most of
# it says the same thing whether the run worked or not. It is printed whole by
log=/tmp/udevd.log
echo "libinput: starting udev"
/usr/lib/systemd/systemd-udevd --debug >"$log" 2>&1 &
udevd=$!

# The daemon is up when it has bound its control socket, which is the last
# thing it does before it waits. It is a file rather than a line of output for
bound=100
waited=0
up=no
while [ "$waited" -lt "$bound" ]; do
    if [ -S /run/udev/control ]; then
        up=yes
        break
    fi
    sleep 0.1
    waited=$((waited + 1))
done
if [ "$up" != yes ]; then
    echo "libinput: the udev daemon never bound its control socket"
    while IFS= read -r line; do
        echo "libinput: | $line"
    done < "$log"
    exit 1
fi

# Binding the socket is the daemon listening; it is not the daemon having
# worked through the devices the machine already had. Every device on a machine
waited=0
classified=no
while [ "$waited" -lt 300 ]; do
    answer="$(/usr/bin/udevadm info --no-pager --query=property \
        --path=/sys/class/input/event0 2>&1)"
    case "$answer" in
    *ID_INPUT=*)
        classified=yes
        break
        ;;
    esac
    sleep 0.1
    waited=$((waited + 1))
done
if [ "$classified" != yes ]; then
    echo "libinput: udev never classified the machine's keyboard"
    # The shell's own `read` and not `cat`: see the note beside the dump below.
    while IFS= read -r line; do
        echo "libinput: | $line"
    done < "$log"
    exit 1
fi
echo "libinput: udev has the machine's devices"

# What the daemon made of the devices, asked in its own words before anything
# else runs. A device udev found and could not classify is a device the library
# is right to refuse, and this is the line that says which of the two happened:
# `ID_INPUT` and its siblings are the whole of what the library looks at.
echo "libinput: udev says of event0:"
/usr/bin/udevadm info --query=property --name=/dev/input/event0 || true
echo "libinput: udev says of event1:"
/usr/bin/udevadm info --query=property --name=/dev/input/event1 || true

# And the classification run again, out loud, for the reason a device can be
# found and still be untagged: what the builtin decides is what the rules
echo "libinput: the classifier says of event0:"
/usr/bin/udevadm test-builtin input_id /sys/class/input/event0 || true

# And what the device says about itself, which is what udev read to decide.
for capability in /sys/class/input/event0/capabilities/*; do
    dump_file "$capability"
done

# And the library. Its own output is the check -- the marker the runner waits
# for is printed by the program, once it has a device with a keyboard's
echo "libinput: starting the input library"
/tests/libinput.elf
status=$?

# Reached only by a run that failed. The program keeps the session alive by
# waiting for events that nothing will send once it has succeeded -- see the
echo "libinput: the library's program exited with status $status"

# What the daemon wrote down about the two devices, which is the half of the
# answer the library did not have. The database is what libudev reads back, so
for record in /run/udev/data/*; do
    dump_file "$record"
done

# And what the device looks like to a program walking `/sys`, for the same
# reason: a description the daemon cannot read is a description nothing above
for attribute in /sys/class/input/event0/*; do
    echo "libinput: sysfs $attribute"
done
dump_file /sys/class/input/event0/uevent

echo "libinput: the udev daemon log follows"
while IFS= read -r line; do
    echo "libinput: | $line"
done < "$log"
exit 1
