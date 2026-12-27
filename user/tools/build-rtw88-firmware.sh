#!/bin/sh
set -eu

mkdir -p "$DESTDIR"
files=$(mktemp)
trap 'rm -f "$files"' EXIT
required=$AETHER_SYSROOT/usr/lib/lcompat/rtw88/firmware.required
sed 's,^,./usr/lib/firmware/,' "$required" > "$files"
test -s "$files"
mkdir -p "$DESTDIR/usr/lib/lcompat/rtw88"
cp "$required" "$DESTDIR/usr/lib/lcompat/rtw88/firmware.list"
echo ./usr/share/doc/firmware-realtek/copyright >> "$files"
ar p "$AETHER_FIRMWARE" data.tar.xz | tar -xJ -C "$DESTDIR" -T "$files"
printf '%s\n' regulatory.db regulatory.db.p7s >> "$DESTDIR/usr/lib/lcompat/rtw88/firmware.list"
