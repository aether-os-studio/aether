mkdir -p src "$out/libexec" "$out/share/wayland"
cp "$src/src/"*.h "$src/src/"*.c src/
patch -s -p1 < "$recipe/native.patch"
cat > config.h <<'HEADER'
#define HAVE_STRNDUP 1
#define HAVE_STRNLEN 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_POSIX_FALLOCATE 0
HEADER
sed -e 's/@WAYLAND_VERSION_MAJOR@/1/g' -e 's/@WAYLAND_VERSION_MINOR@/26/g' \
    -e 's/@WAYLAND_VERSION_MICRO@/0/g' -e 's/@WAYLAND_VERSION@/1.26.0/g' \
    "$src/src/wayland-version.h.in" > src/wayland-version.h
python3 "$src/src/embed.py" "$src/protocol/wayland.dtd" wayland_dtd > src/wayland.dtd.h
scanner=$out/libexec/wayland-scanner
"${HOSTCC:-cc}" -O2 -Wno-deprecated-declarations -D_GNU_SOURCE -Isrc -include config.h \
    src/scanner.c src/wayland-util.c -lexpat -o "$scanner"
xml=$src/protocol/wayland.xml
for side in client server; do
    "$scanner" -s "$side-header" "$xml" "src/wayland-$side-protocol.h"
    "$scanner" -s "$side-header" -c "$xml" "src/wayland-$side-protocol-core.h"
done
"$scanner" -s public-code "$xml" src/wayland-protocol.c
cp "$xml" "$src/protocol/wayland.dtd" "$out/share/wayland/"
cp "$recipe/wayland-aether.h" src/wayland-util.h src/wayland-version.h src/wayland-client*.h \
    src/wayland-server.h src/wayland-server-core.h src/wayland-server-protocol*.h \
    "$src/cursor/wayland-cursor.h" "$src/egl/"*.h "$out/include/"
flags="-I. -Isrc -I$recipe -I$src/cursor -I$src/egl -fvisibility=hidden -include config.h"
sources src/wayland-util.c src/wayland-protocol.c src/connection.c
pool_drain
common=$objects
sources src/wayland-client.c
shared libwayland-client.so.0 -lffi-call -l:libm.so.1
objects=$common
sources src/wayland-server.c src/wayland-shm.c "$recipe/event-loop.c"
shared libwayland-server.so.0 -ldrmdrv -lffi-call -l:libm.so.1
sources "$src/cursor/wayland-cursor.c" "$src/cursor/xcursor.c" "$recipe/cursor.c"
shared libwayland-cursor.so.0 -l:libwayland-client.so.0
sources "$src/egl/wayland-egl.c"
shared libwayland-egl.so.1
install -Dm644 "$src/cursor/cursor-data.h" "$out/include/wayland/cursor-data.h"
license COPYING
