#!/bin/bash
set -eu
sleep 30
# The compositor supervises its UI, and the host verifier rejects either
# process exiting. Also require the live Wayland server to answer a client.
/usr/bin/eglinfo -p wayland > /tmp/greeter-eglinfo.log 2>&1 || {
    cat /tmp/greeter-eglinfo.log
    exit 1
}
cat /run/aether-greeter/session.log
echo 'greeter-check: UI survived 30 seconds'
/usr/bin/aether-greetd-check
for attempt in {1..100}; do
    if grep -q 'authenticated root desktop passed' /tmp/greeter-login-marker 2>/dev/null; then
        break
    fi
    sleep 1
done
sleep 30
test -e /tmp/greeter-login-marker
cat /run/aether-greeter/session.log
/usr/bin/eglinfo -p wayland > /tmp/greeter-return-egl.log 2>&1
echo 'greeter-check: login cycle finished'
