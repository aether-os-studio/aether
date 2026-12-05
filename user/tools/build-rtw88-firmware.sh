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
for file in regulatory.db regulatory.db.p7s; do
    install -m644 "$AETHER_REGDB/$file" "$DESTDIR/usr/lib/firmware/$file"
    echo "$file" >> "$DESTDIR/usr/lib/lcompat/rtw88/firmware.list"
done
install -Dm644 "$AETHER_REGDB/LICENSE" "$DESTDIR/usr/share/licenses/wireless-regdb/LICENSE"
