#!/bin/sh
# Start the compositor on the machine's screen and wait for it to paint.
#

set -u

export PATH=/bin:/usr/bin
export HOME=/root

# The seat the compositor takes, and the one arrangement of libseat this machine
# can keep.
export LIBSEAT_BACKEND=noop

# Which shell the compositor loads, and how long to let it settle. See the note
# at the top for what the two shells are for.
WESTON_SHELL=${WESTON_SHELL:-kiosk}
case "$WESTON_SHELL" in
desktop) settle=4 ;;
*) settle=2 ;;
esac

# Which renderer the compositor composites with. `pixman` is the CPU and is
# what the picture checks run; `gl` is Mesa through EGL and GBM, and it is the
WESTON_RENDERER=${WESTON_RENDERER:-pixman}

# How long this script is willing to wait for the machine to be the machine it
# is about, in tenths of a second. It is one bound for two waits rather than
bound=200

# The configuration file, named to the compositor on its command line below and
# to its clients through the environment. The two are not the same mechanism and
export WESTON_CONFIG_FILE=/weston.ini

# Weston refuses to start without a runtime directory, and it is the file API
# of the ported libc that makes one: mkdir goes to the state server, chmod
export XDG_RUNTIME_DIR=/tmp/weston-runtime

echo "weston: the machine, as this script finds it"
for node in /dev/dri/card0 /dev/tty0 /dev/tty1 /dev/console; do
    if [ -e "$node" ]; then
        echo "weston: $node is there"
    else
        echo "weston: $node is missing"
    fi
done

# What the compositor is going to search for its card, read the way it reads it.
#
echo "weston: what /sys shows"
for probe in /sys /sys/class /sys/class/drm /sys/class/drm/card0; do
    if [ -d "$probe" ]; then
        echo "weston: $probe is a directory"
    elif [ -e "$probe" ]; then
        echo "weston: $probe is there and is not a directory"
    else
        echo "weston: $probe is missing"
    fi
done
echo "weston: /sys/class/drm holds:"
for entry in /sys/class/drm/*; do
    echo "weston:   $entry"
done
echo "weston: the card's uevent says:"
cat /sys/class/drm/card0/uevent 2>/dev/null || echo "weston:   (nothing)"
echo "weston: the card's subsystem is:"
if [ -L /sys/class/drm/card0/subsystem ]; then
    echo "weston:   a link to $(readlink /sys/class/drm/card0/subsystem)"
elif [ -e /sys/class/drm/card0/subsystem ]; then
    echo "weston:   there, and not a link"
else
    echo "weston:   missing"
fi

# And then wait for the card the inventory above has just reported on, which is
# the reason the inventory is taken where it is rather than here: it is a report
waited=0
while [ ! -e /dev/dri/card0 ] && [ "$waited" -lt "$bound" ]; do
    sleep 0.1
    waited=$((waited + 1))
done
if [ ! -e /dev/dri/card0 ]; then
    echo "weston: the card node never appeared"
    exit 1
fi
echo "weston: the card node is there, after $((waited / 10)).$((waited % 10))s"

# And the card asked the way the compositor is about to ask it: the node opened
# and libdrm's requests sent, which arrive through the C library rather than
echo "weston: asking for the card the way the compositor will"
if ! /tests/card.elf; then
    echo "weston: the machine's card did not answer a client"
    exit 1
fi

rm -rf "$XDG_RUNTIME_DIR"
if ! mkdir -p "$XDG_RUNTIME_DIR"; then
    echo "weston: cannot make $XDG_RUNTIME_DIR"
    exit 1
fi
if ! chmod 700 "$XDG_RUNTIME_DIR"; then
    echo "weston: cannot set the mode of $XDG_RUNTIME_DIR"
    exit 1
fi

# The compositor's own log goes where its standard error goes, which on this
# machine is the console: the check's log is then the compositor's log, in the
echo "weston: starting the compositor with the $WESTON_RENDERER renderer"
weston \
    --backend=drm \
    --shell="$WESTON_SHELL" \
    --renderer="$WESTON_RENDERER" \
    --socket=wayland-0 \
    --config=/weston.ini &
pid=$!

# The compositor is up when it has bound its socket. That is the last thing it
# does before it begins servicing the card -- the backend is loaded, the shell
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
    echo "weston: the compositor never bound its socket"
    exit 1
fi

# Binding the socket is the compositor listening; it is not the compositor
# having painted. The output is enabled on the first repaint after the backend
sleep "$settle"

echo "weston: the compositor is up and has painted"

# The compositor runs until the machine is torn down around it. `wait` is what
# keeps this script alive; if the compositor exits on its own it is because it
wait "$pid"
status=$?
echo "weston: the compositor exited with status $status"
exit 1
