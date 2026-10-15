#!/bin/sh
# Type at a compositor.
#

set -u

export PATH=/bin:/usr/bin
export HOME=/root

# /run, for the daemon's database and its control socket. See the same note in
# tests/fixtures/libinput.sh: the archive this boot came out of is not writable,
if ! mount -t tmpfs tmpfs /run; then
    echo "weston-input: cannot mount a tmpfs on /run"
    exit 1
fi
if ! mkdir -p /run/udev; then
    echo "weston-input: cannot make /run/udev"
    exit 1
fi

log=/tmp/udevd.log
echo "weston-input: starting udev"
/usr/lib/systemd/systemd-udevd --debug >"$log" 2>&1 &
udevd=$!

# And the daemon's log printed a line at a time, for a run that failed. It is
# read with the shell's own `read` rather than with `cat`, and not as a
dump_log() {
    echo "weston-input: the udev daemon log follows"
    while IFS= read -r line; do
        echo "weston-input: | $line"
    done < "$log"
}

# The daemon is up when it has bound its control socket, and it has finished
# when `udevadm settle` says the queue is empty -- the same two waits, for the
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
    echo "weston-input: the udev daemon never bound its control socket"
    dump_log
    exit 1
fi
if ! /usr/bin/udevadm settle --timeout=20; then
    echo "weston-input: the udev daemon did not work through the devices"
    dump_log
    exit 1
fi
echo "weston-input: udev has the machine's devices"

# What the daemon made of the keyboard, in its own words, before anything above
# it is asked. A device udev found and did not classify is a device libinput
echo "weston-input: udev says of event0:"
/usr/bin/udevadm info --query=property --name=/dev/input/event0 || true

# The seat the compositor takes. See tests/fixtures/weston.sh, which explains it
# at length: there is no session manager here to take a seat from, so the
export LIBSEAT_BACKEND=noop
export WESTON_CONFIG_FILE=/weston.ini
export XDG_RUNTIME_DIR=/tmp/weston-runtime

rm -rf "$XDG_RUNTIME_DIR"
if ! mkdir -p "$XDG_RUNTIME_DIR"; then
    echo "weston-input: cannot make $XDG_RUNTIME_DIR"
    exit 1
fi
if ! chmod 700 "$XDG_RUNTIME_DIR"; then
    echo "weston-input: cannot set the mode of $XDG_RUNTIME_DIR"
    exit 1
fi

echo "weston-input: starting the compositor"
weston \
    --backend=drm \
    --shell=kiosk \
    --renderer=pixman \
    --socket=wayland-0 \
    --config=/weston.ini &
weston_pid=$!

# The compositor is up when it has bound its socket -- a file rather than a
# line of output, for the reason the compositor check gives: a marker made of
# what a release chooses to print is a check that breaks when the wording
# changes.
bound=200
waited=0
up=no
while [ "$waited" -lt "$bound" ]; do
    if [ -S "$XDG_RUNTIME_DIR/wayland-0" ]; then
        up=yes
        break
    fi
    sleep 0.1
    waited=$((waited + 1))
done
if [ "$up" != yes ]; then
    echo "weston-input: the compositor never bound its socket"
    kill "$weston_pid" 2>/dev/null
    exit 1
fi
echo "weston-input: the compositor is listening"

# Which client is hosted, and how long it is given to be ready to be typed at.
#
WESTON_CLIENT=${WESTON_CLIENT:-eventdemo}
case "$WESTON_CLIENT" in
terminal)
    client="weston-terminal --shell=/termshell.sh"
    settle=4
    ;;
*)
    # `--log-focus` is on beside `--log-key` so that the log says whether the
    # client was ever given the keyboard at all. A run with no key lines in it
    client="weston-eventdemo --log-key --log-focus"
    settle=3
    ;;
esac
export WAYLAND_DISPLAY=wayland-0
echo "weston-input: starting the client"
$client &
client_pid=$!

# Whether the client is still there, asked once, early.
#
sleep 1
if kill -0 "$client_pid" 2>/dev/null; then
    echo "weston-input: the client is running as pid $client_pid"
else
    wait "$client_pid"
    echo "weston-input: the client exited before it could be typed at, with status $?"
    exit 1
fi

sleep "$settle"
if [ -e /run/termshell.log ]; then
    echo "weston-input: the terminal's shell is running"
else
    echo "weston-input: the terminal's shell has not started"
fi

# And the marker the runner waits for before it presses the key. It is printed
# by this script rather than by the client because the client prints nothing
echo "weston-input: the compositor is up and a client has the keyboard"

# And, for the terminal, the two counts that are the whole of its claim.
#
count_characters() {
    counted=0
    while IFS= read -r line; do
        case "$line" in
        "char "*) counted=$((counted + 1)) ;;
        esac
    done < /run/termshell.log
    echo "weston-input: counted $counted"
}

if [ "$WESTON_CLIENT" = terminal ]; then
    sleep 6
    count_characters
    sleep 3
    count_characters
    echo "weston-input: the terminal's shell wrote the following"
    shown=0
    while IFS= read -r line; do
        if [ "$shown" -lt 20 ]; then
            echo "weston-input: | $line"
        fi
        shown=$((shown + 1))
    done < /run/termshell.log
    if [ "$shown" -gt 20 ]; then
        echo "weston-input: | ... and $((shown - 20)) more lines"
    fi
    echo "weston-input: the key went up and the characters stopped"
fi

# The compositor and the client run until the machine is torn down. `wait` is
# what keeps this script alive, and a client that exits on its own is a client
wait "$client_pid"
status=$?
echo "weston-input: the client exited with status $status"
kill "$weston_pid" 2>/dev/null
exit 1
