#!/bin/sh
set -eu

mkdir -p "$DESTDIR"
# Keep the canonical WLAN blobs and Debian's compatibility symlinks.
ar p "$AETHER_FIRMWARE" data.tar.xz |
    tar -xJ -C "$DESTDIR" --wildcards --no-wildcards-match-slash \
        './usr/lib/firmware/intel/iwlwifi' './usr/lib/firmware/iwlwifi-*' \
        './usr/share/doc/firmware-iwlwifi/copyright'
