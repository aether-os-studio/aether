version=1.16.2
mkdir -p dbus "$out/include/dbus-1.0/dbus" "$out/lib/pkgconfig" \
    "$out/share/dbus-1"
cp "$recipe/config.h" config.h
sed -e 's/@DBUS_INT64_TYPE@/long long/g' \
    -e 's/@DBUS_INT64_MODIFIER@/ll/g' \
    -e 's/@DBUS_INT64_CONSTANT@/val ## LL/g' \
    -e 's/@DBUS_UINT64_CONSTANT@/val ## ULL/g' \
    -e 's/@DBUS_INT32_TYPE@/int/g' -e 's/@DBUS_INT16_TYPE@/short/g' \
    -e 's/@DBUS_SIZEOF_VOID_P@/__SIZEOF_POINTER__/g' \
    -e 's/@DBUS_MAJOR_VERSION@/1/g' -e 's/@DBUS_MINOR_VERSION@/16/g' \
    -e 's/@DBUS_MICRO_VERSION@/2/g' -e "s/@DBUS_VERSION@/$version/g" \
    "$src/dbus/dbus-arch-deps.h.in" > dbus/dbus-arch-deps.h
flags="-Dmain=port_main -I$build -I$src -I$src/dbus -I$recipe"
meson_list() {
    awk -v list="$2" -v prefix="$1" '
        $1 == list && $2 == "=" { reading = 1; next }
        reading && /^]/ { exit }
        reading && $1 ~ /^\047/ { split($0, parts, "\047"); print prefix "/" parts[2] }
    ' "$1/meson.build"
}
sources $(meson_list "$src/dbus" dbus_lib_sources) \
    $(meson_list "$src/dbus" dbus_shared_sources) \
    "$src/dbus/dbus-uuidgen.c" "$src/dbus/dbus-file-unix.c" \
    "$src/dbus/dbus-pipe-unix.c" "$src/dbus/dbus-sysdeps-pthread.c" \
    "$src/dbus/dbus-sysdeps-unix.c" "$src/dbus/dbus-userdb.c" \
    "$recipe/transport.c" "$recipe/sysdeps-aether.c" "$recipe/client-stream.c"

cat > version.map <<'MAP'
{ global: dbus_*; _dbus_*; local: *; };
MAP
shared libdbus-1.so.3 --version-script=version.map
ln -sf libdbus-1.so.3 "$out/lib/libdbus-1.so"
sources $(meson_list "$src/dbus" dbus_util_sources) \
    "$src/dbus/dbus-sysdeps-util-unix.c" "$src/dbus/dbus-userdb-util.c"
utilities=$objects
sources $(meson_list "$src/bus" libdbus_daemon_internal_sources) \
    "$src/bus/dir-watch-default.c" "$src/bus/main.c"
program dbus-daemon -l:libdbus-1.so.3 -l:libexpat.so.1

objects=$utilities
sources "$src/tools/dbus-send.c" "$src/tools/tool-common.c" "$src/tools/dbus-print-message.c"
program dbus-send -l:libdbus-1.so.3
objects=$utilities
sources "$src/tools/dbus-uuidgen.c"
program dbus-uuidgen -l:libdbus-1.so.3

for name in address bus connection errors macros memory message misc pending-call \
    protocol server shared signature syntax threads types; do
    cp "$src/dbus/dbus-$name.h" "$out/include/dbus-1.0/dbus/"
done
cp dbus/dbus-arch-deps.h "$src/dbus/dbus.h" "$recipe/dbus-aether.h" "$out/include/dbus-1.0/dbus/"
cp "$recipe/session.conf" "$out/share/dbus-1/session.conf"
cat > "$out/lib/pkgconfig/dbus-1.pc" <<PC
prefix=/usr
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: dbus
Description: D-Bus message bus
Version: $version
Libs: -L\${libdir} -ldbus-1
Cflags: -I\${includedir}/dbus-1.0
PC
license COPYING
