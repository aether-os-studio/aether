#!/bin/sh
# Bring udev up on the devices this machine publishes, and ask it what it saw.
#

set -u

export PATH=/bin:/usr/bin
export HOME=/root

if ! /tests/libc.elf uevent-check; then
    echo "udev: netlink source and credentials check failed"
    exit 1
fi

# /run is where a runtime system keeps what describes the machine it is on --
# the daemon's control socket, and the database it builds -- so it has to be
if ! mount -t tmpfs tmpfs /run; then
    echo "udev: cannot mount a tmpfs on /run"
    exit 1
fi
if ! mkdir -p /run/udev; then
    echo "udev: cannot make /run/udev"
    exit 1
fi

# The daemon's own log is kept rather than printed, because it is long and
# most of it is the same whether the run worked or not. It is printed at the
log=/tmp/udevd.log

# The daemon's log, a line at a time and with this script's marker on each, for
# a run that failed. The shell's own `read` rather than `cat`, which copies a
dump_log() {
    echo "udev: the daemon log follows"
    while IFS= read -r line; do
        echo "udev: | $line"
    done < "$log"
}

echo "udev: starting the daemon"
/usr/lib/systemd/systemd-udevd --debug >"$log" 2>&1 &
udevd=$!

# The daemon is up when it has bound its control socket, which is the thing
# `udevadm` talks to and the last thing the daemon does before it waits. It is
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
    echo "udev: the daemon never bound its control socket"
    dump_log
    exit 1
fi
echo "udev: the daemon is up"

# Driver discovery is asynchronous. Wait for the DRM sysfs entry before
# coldplug so this check also exercises the device compositors enumerate.
waited=0
while [ ! -e /sys/class/drm/card0/uevent ] && [ "$waited" -lt "$bound" ]; do
    sleep 0.1
    waited=$((waited + 1))
done
if [ ! -e /sys/class/drm/card0/uevent ]; then
    echo "udev: the DRM device never appeared"
    dump_log
    exit 1
fi

# The first thing asked of the daemon is that it say the machine's devices
# again: `udevadm trigger` writes an action to every device's uevent, which is
echo "udev: asking for every device to be announced again"
/usr/bin/udevadm trigger --action=add --verbose 2>&1
failed=no
if /usr/bin/udevadm settle --timeout=20; then
    echo "udev: the daemon worked through the events"
else
    echo "udev: the daemon did not work through the events"
    failed=yes
fi

# udev's own client, asking the daemon the question libinput asks. `--query`
# is the answer `libudev`'s accessors are built from -- the device's
ask() {
    /usr/bin/udevadm info --no-pager --query=all --path="$1" 2>&1
}

# Both devices the machine has, by the name the state server published them
# under. The number in the name is the device's place in the driver's own
for index in 0 1; do
    node="/sys/class/input/event$index"
    name="/dev/input/event$index"
    answer="$(ask "$node")"
    echo "udev: what the daemon says about $node"
    printf '%s\n' "$answer"
    case "$answer" in
    *"DEVNAME=$name"*)
        echo "udev: the daemon knows $node as $name"
        ;;
    *)
        echo "udev: the daemon does not know $node as $name"
        failed=yes
        ;;
    esac
    parent="/sys/class/input/input$index"
    if [ "$(cd -P "$node/device" && pwd -P)" != "$(cd -P "$parent" && pwd -P)" ] ||
       [ ! -r "$parent/capabilities/ev" ]; then
        echo "udev: $node is missing its input parent or capabilities"
        failed=yes
    fi
done

answer="$(ask /sys/class/drm/card0)"
printf '%s\n' "$answer"
case "$answer" in
*"DEVNAME=/dev/dri/card0"*"DEVTYPE=drm_minor"*"USEC_INITIALIZED="*"master-of-seat"*)
    echo "udev: the DRM card is initialized and assigned to a seat"
    ;;
*)
    echo "udev: the DRM card was not processed"
    failed=yes
    ;;
esac

if [ "$failed" = yes ]; then
    dump_log
    exit 1
fi

echo "udev: udev found the input devices this machine publishes"

# The daemon stays in the foreground of this session rather than being left
# behind it. Smoke mode takes its picture of the machine a third of a second
wait "$udevd"
echo "udev: the daemon exited with status $?"
exit 1
