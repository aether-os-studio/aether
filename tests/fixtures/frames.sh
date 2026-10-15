#!/bin/sh
# Start the compositor on the machine's screen, then draw into it and count the
# frames.

set -u

export PATH=/bin:/usr/bin
export HOME=/root

# The seat, which on this machine is no seat management at all. See
# tests/fixtures/weston.sh for the whole of why: one program is on the screen and
export LIBSEAT_BACKEND=noop

# Weston refuses to start without a runtime directory, and it is the ported
# libc's file API that makes one -- `mkdir` goes to the state server, `chmod`
export XDG_RUNTIME_DIR=/tmp/weston-runtime

# Which renderer the compositor composites with, and the whole of what tells
# this run apart from its pair. `pixman` is the CPU and `gl` is Mesa through
WESTON_RENDERER=${WESTON_RENDERER:-pixman}

# The card, which is not there yet and has to be waited for.
#
bound=200
waited=0
while [ ! -e /dev/dri/card0 ] && [ "$waited" -lt "$bound" ]; do
    sleep 0.1
    waited=$((waited + 1))
done
if [ ! -e /dev/dri/card0 ]; then
    echo "frames: the card node never appeared"
    exit 1
fi
echo "frames: the card node is there, after $((waited / 10)).$((waited % 10))s"

rm -rf "$XDG_RUNTIME_DIR"
if ! mkdir -p "$XDG_RUNTIME_DIR"; then
    echo "frames: cannot make $XDG_RUNTIME_DIR"
    exit 1
fi
if ! chmod 700 "$XDG_RUNTIME_DIR"; then
    echo "frames: cannot set the mode of $XDG_RUNTIME_DIR"
    exit 1
fi

echo "frames: starting the compositor with the $WESTON_RENDERER renderer"
weston \
    --backend=drm \
    --shell=kiosk \
    --renderer="$WESTON_RENDERER" \
    --socket=wayland-0 \
    --config=/weston.ini &
pid=$!

# The socket is bound last, after the backend has opened the card and the shell
# has loaded, so waiting for it is waiting for everything the client needs to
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
    echo "frames: the compositor never bound its socket"
    exit 1
fi

# Binding the socket is the compositor listening, and the first frame is
# painted on the first repaint after that. The client is given a moment so that
sleep 1

# The client's own lines are its answer; this script only reports whether it
# ran to the end. A client that could not reach the compositor, or whose
echo "frames: drawing into the compositor"
if /tests/frames.elf; then
    echo "frames: the compositor drew every frame the client asked for"
else
    echo "frames: the client did not finish"
    exit 1
fi

# The session stays up until the machine is torn down around it. The client has
# exited, so nothing is drawing any more, but the compositor is still the
wait "$pid"
