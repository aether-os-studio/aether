#!/bin/bash
set -u

trap 'if [ "$?" != 0 ]; then cat /root/.cache/umbriel/umbriel-stderr.log 2>/dev/null; fi' EXIT

TERM=xterm-256color /usr/bin/clear > /tmp/clear-output || exit 1
[ -s /tmp/clear-output ] || exit 1
[ -r /usr/share/noctalia/assets/noctalia-wallpaper.png ] || exit 1
echo 'session-check: installed terminfo and wallpaper passed'

/usr/bin/dbus-send --system --print-reply --dest=org.freedesktop.DBus \
    /org/freedesktop/DBus org.freedesktop.DBus.ListNames || exit 1
/usr/bin/dbus-send --session --print-reply --dest=org.freedesktop.DBus \
    /org/freedesktop/DBus org.freedesktop.DBus.ListNames || exit 1
echo 'session-check: system and session D-Bus passed'
/usr/bin/dbus-send --system --print-reply --reply-timeout=10000 \
    --dest=org.freedesktop.login1 /org/freedesktop/login1 \
    org.freedesktop.DBus.Introspectable.Introspect > /tmp/session-logind.log 2>&1 || {
    cat /tmp/session-logind.log
    exit 1
}
echo 'session-check: standalone logind passed'

ready=no
for ((attempt=0; attempt<100; attempt++)); do
    state=$(/usr/bin/nmcli -t -f RUNNING general 2>/dev/null || true)
    if [ "$state" = running ]; then
        ready=yes
        break
    fi
    sleep 0.1
done
[ "$ready" = yes ] || exit 1
echo 'session-check: NetworkManager is running'

/usr/bin/dbus-send --system --print-reply --reply-timeout=10000 \
    --dest=org.freedesktop.nm_dispatcher /org/freedesktop/nm_dispatcher \
    org.freedesktop.DBus.Introspectable.Introspect > /tmp/nm-dispatcher-introspect.log 2>&1 || {
    cat /tmp/nm-dispatcher-introspect.log
    exit 1
}
echo 'session-check: system service activation passed'

if [ "${AETHER_COMPOSITOR:-}" = umbriel ]; then
    for ((attempt=0; attempt<200; attempt++)); do
        [ -S "$XDG_RUNTIME_DIR/noctalia-$WAYLAND_DISPLAY.sock" ] && break
        sleep 0.1
    done
    echo "session-check: launcher-start $EPOCHREALTIME"
    /usr/bin/noctalia msg panel-open launcher || exit 1
    /usr/bin/noctalia msg status > /tmp/launcher-status.json || exit 1
    cat /tmp/launcher-status.json
    grep -q '"activePanelId": "launcher"' /tmp/launcher-status.json || exit 1
    for ((attempt=0; attempt<100; attempt++)); do
        /usr/bin/umbriel layers --json > /tmp/launcher-layers.json || exit 1
        grep -q '"focused":true' /tmp/launcher-layers.json && break
        sleep 0.02
    done
    cat /tmp/launcher-layers.json
    echo "session-check: launcher-mapped $EPOCHREALTIME"
    echo 'session-check: launcher inspection ready'
    sleep 5
    /usr/bin/noctalia msg panel-close launcher || exit 1

    /usr/bin/alacritty -v --socket /tmp/alacritty-check.sock --title aether-alacritty-check \
        -e /bin/bash -c 'echo session-check: alacritty PTY shell started; echo ready > /tmp/alacritty-ready; sleep 60' &
    alacritty=$!
    /usr/bin/umbriel msg spawn '/usr/bin/xmessage -title aether-x11-check -timeout 60 aether-x11-check' || exit 1
    for ((attempt=0; attempt<100; attempt++)); do
        [ -s /tmp/alacritty-ready ] && break
        kill -0 "$alacritty" 2>/dev/null || break
        sleep 0.1
    done
    kill -0 "$alacritty" || exit 1
    [ -s /tmp/alacritty-ready ] || exit 1
    echo 'session-check: alacritty PTY shell started'
    [ -S /tmp/alacritty-check.sock ] || exit 1
    /usr/bin/alacritty msg --socket /tmp/alacritty-check.sock get-config \
        > /tmp/alacritty-config || exit 1
    [ -s /tmp/alacritty-config ] || exit 1
    echo 'session-check: alacritty socket IPC passed'
    for ((attempt=0; attempt<100; attempt++)); do
        /usr/bin/umbriel windows --json > /tmp/desktop-windows.json || exit 1
        grep -q '"title":"aether-x11-check"' /tmp/desktop-windows.json && break
        sleep 0.1
    done
    cat /tmp/desktop-windows.json
    echo 'session-check: desktop windows inspection ready'
fi

/usr/bin/weston-terminal &
terminal=$!
/usr/bin/eglinfo -p wayland > /tmp/eglinfo-wayland.log 2>&1
status=$?
echo "session-check: eglinfo-wayland status=$status"
[ "$status" = 0 ] || exit 1
/usr/bin/eglinfo > /tmp/eglinfo-all.log 2>&1
status=$?
echo "session-check: eglinfo-all status=$status"
[ "$status" -lt 128 ] || exit 1
/usr/bin/aether-frame-check || exit 1

expected=0
for ((batch=0; batch<3; batch++)); do
    compgen -f /usr/bin/ > /tmp/completion-list || exit 1
    mapfile -t completions < /tmp/completion-list
    count=${#completions[@]}
    echo "session-check: completion start $batch"
    for ((i=0; i<10; i++)); do
        compgen -f /usr/bin/ > /dev/null || exit 1
    done
    echo "session-check: completion end $batch count=$count"
    [ "$count" -gt 0 ] || exit 1
    if [ "$batch" = 0 ]; then
        expected=$count
    else
        [ "$count" = "$expected" ] || exit 1
    fi
done

# The session sends stdout to its log pipe. Flush frame reports per line so
# the host can verify rendering while the client is still running.
vblank_mode=0 _STDBUF_O=L LD_PRELOAD=/usr/lib/libaether-test-stdio.so /usr/bin/es2gears_wayland &
gears=$!
sleep 60
kill -0 "$terminal" || exit 1
kill -0 "$gears" || exit 1
kill "$terminal" || exit 1
wait "$terminal" 2>/dev/null || true
sleep 10
state=$(/usr/bin/nmcli -t -f RUNNING general 2>/dev/null) || exit 1
[ "$state" = running ] || exit 1
echo 'session-check: NetworkManager responds after terminal exit'
echo 'session-check: terminal and GL client survived 60 seconds'
wait "$gears"
