#!/bin/sh
set -eu

for file in regulatory.db regulatory.db.p7s; do
    install -Dm644 "$AETHER_SOURCE/$file" "$DESTDIR/usr/lib/firmware/$file"
done
install -Dm644 "$AETHER_SOURCE/LICENSE" "$DESTDIR/usr/share/licenses/wireless-regdb/LICENSE"
