#!/bin/bash
# The browser and the icon loader under it: gdk-pixbuf draws SVG by talking to
# glycin over a private D-Bus connection, and that is what this asks for.
#

set -u

export HOME=/root
export PATH=/bin:/usr/bin
export LIBSEAT_BACKEND=noop
export XDG_RUNTIME_DIR=/tmp/netsurf-runtime
export WAYLAND_DISPLAY=wayland-netsurf
unset DISPLAY

# The icon GTK falls back to when one is missing, read through the loader the
# browser reads its own icons with.
/usr/bin/gdk-pixbuf-pixdata \
	/usr/share/icons/Adwaita/scalable/status/image-missing.svg \
	/tmp/image-missing.pixdata || exit 1
[ -s /tmp/image-missing.pixdata ] || exit 1
echo 'netsurf: the SVG loader ran'

rm -rf "$XDG_RUNTIME_DIR"
mkdir -p "$XDG_RUNTIME_DIR" || exit 1
chmod 700 "$XDG_RUNTIME_DIR" || exit 1

# A compositor with no display behind it: the browser wants a seat to draw on
# and not a screen, and this is the backend that needs neither a card nor a GPU.
echo 'netsurf: starting the compositor'
/usr/bin/weston --backend=headless --renderer=pixman --shell=kiosk \
	--width=800 --height=600 --socket="$WAYLAND_DISPLAY" \
	> /tmp/weston.log 2>&1 &
compositor=$!

up=no
for ((attempt = 0; attempt < 200; attempt++)); do
	if [ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]; then
		up=yes
		break
	fi
	kill -0 "$compositor" 2>/dev/null || break
	sleep 0.1
done
if [ "$up" != yes ]; then
	cat /tmp/weston.log
	echo 'netsurf: the compositor never bound its socket'
	exit 1
fi
echo 'netsurf: the compositor is up'

cat > /tmp/netsurf-check.html <<'HTML'
<html><head><title>netsurf-check</title></head>
<body><h1>netsurf-check</h1><p>The browser drew this page.</p></body></html>
HTML

echo 'netsurf: starting the browser'
/usr/bin/dbus-run-session -- /usr/bin/netsurf-gtk3 /tmp/netsurf-check.html \
	> /tmp/netsurf.log 2>&1 &
browser=$!

# Long enough to be well past the point where it bailed out before, and the
# reading is taken while it is still running.
for ((attempt = 0; attempt < 300; attempt++)); do
	kill -0 "$browser" 2>/dev/null || break
	sleep 0.1
done
cat /tmp/netsurf.log
if ! kill -0 "$browser" 2>/dev/null; then
	echo 'netsurf: the browser exited'
	exit 1
fi
# The warning the failure used to come with, which says the same thing without
# taking the program down with it.
if grep -q 'Could not load a pixbuf from icon theme' /tmp/netsurf.log; then
	echo 'netsurf: the icon theme could not be read'
	exit 1
fi
echo 'netsurf: the browser is up'

kill "$browser" 2>/dev/null
wait "$browser" 2>/dev/null
kill "$compositor" 2>/dev/null
wait "$compositor" 2>/dev/null
echo 'netsurf: the SVG loader and the browser ran'
