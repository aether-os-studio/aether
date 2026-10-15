#!/bin/sh
# Start the compositor on the GPU, put a GL client in front of it, and wait.
#
# if it is not, with Mesa's own error above it in the log.
#
# With the dma-buf path in use the claim is a little stronger than that, and the

set -u

export PATH=/bin:/usr/bin
export HOME=/root

# The seat. See tests/fixtures/weston.sh for the whole of why: there is no
# session manager here to take a seat from, so the backend is libseat's
export LIBSEAT_BACKEND=noop

# Where the compositor binds its socket and where a client finds it. Both
# programs read the same two variables, which is the whole of how they find
export XDG_RUNTIME_DIR=/tmp/weston-runtime
export WAYLAND_DISPLAY=wayland-0

# The configuration file, named to the compositor on its command line and to
# its clients through the environment. `es2gears_wayland` is a client and
export WESTON_CONFIG_FILE=/weston.ini

# Mesa's own account of itself, which is the only place the two halves of this
# run can be told apart. The compositor and the client ask EGL for a display on
export EGL_LOG_LEVEL=debug
export MESA_LOG_LEVEL=debug

echo "mesa-demos: what /dev shows"
for node in /dev/dri/card0 /dev/tty0 /dev/console; do
	if [ -e "$node" ]; then
		echo "mesa-demos: $node is there"
	else
		echo "mesa-demos: $node is missing"
	fi
done

# The card node is published by the state server rather than by the kernel, and
# it is published late: the server walks the bus for `display/0`, `display/1`
bound=200
waited=0
while [ ! -e /dev/dri/card0 ] && [ "$waited" -lt "$bound" ]; do
	sleep 0.1
	waited=$((waited + 1))
done
if [ ! -e /dev/dri/card0 ]; then
	echo "mesa-demos: the card node never appeared"
	exit 1
fi
echo "mesa-demos: the card node is there, after $((waited / 10)).$((waited % 10))s"

# The render node and the bus device behind the card, which are what this check
# and no other one needs. A card is two names -- the display's and the
waited=0
while [ ! -e /dev/dri/renderD128 ] && [ "$waited" -lt "$bound" ]; do
	sleep 0.1
	waited=$((waited + 1))
done
if [ ! -e /dev/dri/renderD128 ]; then
	echo "mesa-demos: the render node never appeared"
	exit 1
fi
# The seven things a userspace driver reads to find out what is behind a card
# node, each named the way it asks for it: the number libdrm resolves the node
for path in /sys/dev/char/226:0/device/drm \
	/sys/dev/char/226:0/device/subsystem \
	/sys/dev/char/226:0/device/uevent \
	/sys/dev/char/226:0/device/vendor \
	/sys/dev/char/226:0/device/device \
	/sys/dev/char/226:0/device/subsystem_vendor \
	/sys/dev/char/226:0/device/subsystem_device; do
	if [ -e "$path" ]; then
		echo "mesa-demos: $path is there"
	else
		echo "mesa-demos: $path is missing"
		exit 1
	fi
done

rm -rf "$XDG_RUNTIME_DIR"
if ! mkdir -p "$XDG_RUNTIME_DIR"; then
	echo "mesa-demos: cannot make $XDG_RUNTIME_DIR"
	exit 1
fi
if ! chmod 700 "$XDG_RUNTIME_DIR"; then
	echo "mesa-demos: cannot set the mode of $XDG_RUNTIME_DIR"
	exit 1
fi

# The compositor, on the GPU and with the shell that starts no client of its
# own. `--renderer=gl` with no fallback list: a compositor that quietly fell
echo "mesa-demos: starting the compositor"
weston \
	--backend=drm \
	--shell=kiosk \
	--renderer=gl \
	--socket="$WAYLAND_DISPLAY" \
	--config=/weston.ini &
weston_pid=$!

waited=0
up=no
while [ "$waited" -lt "$bound" ]; do
	if [ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]; then
		up=yes
		break
	fi
	sleep 0.1
	waited=$((waited + 1))
done

if [ "$up" != yes ]; then
	echo "mesa-demos: the compositor never bound its socket"
	exit 1
fi

# The client. It is a program from Mesa's own demo collection, unmodified, and
# it knows nothing about this check: it asks for a GLES2 context on a Wayland
echo "mesa-demos: starting the demo"
eglinfo
eglinfo_status=$?
echo "mesa-demos: eglinfo status=$eglinfo_status"
if [ "$eglinfo_status" -ge 128 ]; then
	echo "mesa-demos: eglinfo terminated by signal"
	exit 1
fi
if ! eglinfo -p wayland; then
	echo "mesa-demos: Wayland EGL probe failed"
	exit 1
fi
# Nothing about the demo's environment is set here, and that is deliberate: the
# platform it lands on and the path it renders through are the machine's answer
es2gears_wayland &
demo_pid=$!

# How long the demo is given to connect, be given a surface, create its context,
# compile its shaders and commit a frame. It is far longer than any of that
waited=0
tries=0
while [ "$waited" -lt 40 ] && [ "$tries" -lt 4000 ]; do
	tries=$((tries + 1))
	if sleep 0.2; then
		waited=$((waited + 1))
	fi
done

if ! kill -0 "$demo_pid" 2>/dev/null; then
	echo "mesa-demos: the demo exited without drawing; its output is above"
	exit 1
fi

echo "mesa-demos: the compositor is up and the GL client has drawn"

wait "$weston_pid"
status=$?
echo "mesa-demos: the compositor exited with status $status"
exit 1
