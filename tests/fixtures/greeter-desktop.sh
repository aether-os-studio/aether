#!/bin/bash
set -eu
# Allow the authenticated shell to finish loading before logging out.
sleep 60
test -S "$XDG_RUNTIME_DIR/noctalia-$WAYLAND_DISPLAY.sock"
/usr/bin/eglinfo -p wayland > /tmp/greeter-desktop-egl.log 2>&1
test "$(id -un)" = root
test "$(id -u)" = 0
nmcli -t -f RUNNING general | grep -q running
echo 'greeter-check: authenticated root desktop passed' | tee /tmp/greeter-login-marker > /dev/console
sleep 5
exit 0
