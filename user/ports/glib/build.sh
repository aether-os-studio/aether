. "$tools_dir/meson-media.sh"
cp "$recipe/gdbus-aether-stream.c" "$src/gio/"
cp "$recipe/gdbus-aether-stream.h" "$src/gio/"
sed "s|^prefix=/usr$|prefix=$sdk|" "$lib/pkgconfig/libffi.pc" > "$pc/libffi.pc"

meson setup --wipe target "$src" --cross-file cross.ini --prefix=/usr --libdir=lib \
    -Dgio=true -Dtests=false -Dinstalled_tests=false -Dman-pages=disabled \
    -Ddocumentation=false -Dintrospection=disabled -Dlibmount=disabled \
    -Dselinux=disabled -Dsysprof=disabled -Dnls=disabled -Dxattr=false \
    -Dpcre2:grep=false -Dpcre2:jit=disabled \
    --force-fallback-for=libpcre2-8,intl
meson compile -C target -j "${XBSTRAP_PARALLELISM:-4}" \
    glib-2.0 gobject-2.0 gthread-2.0 gmodule-2.0 gio-2.0 \
    girepository/gi-visibility.h pcre2-posix pcre2-16 pcre2-32
meson install -C target --no-rebuild --tags devel --destdir "$DESTDIR"
mkdir -p "$out/bin"
cp target/gobject/glib-mkenums target/gobject/glib-genmarshal "$out/bin/"
chmod 0755 "$out/bin/glib-mkenums" "$out/bin/glib-genmarshal"
for library in glib gobject gthread gmodule gio; do
    cp -L "target/$library/lib$library-2.0.so.0" \
        "$out/lib/lib$library-2.0.so.0"
done
cp -L target/subprojects/proxy-libintl/libintl.so.8 "$out/lib/libintl.so.8"
sed -i 's/static gpointer type_name##_parent_class = NULL;/static gpointer type_name##_parent_class __attribute__((unused)) = NULL;/' \
    "$out/include/glib-2.0/gobject/gtype.h"

license COPYING
cp "$src/subprojects/pcre2-10.44/LICENCE" "$out/share/licenses/glib/PCRE2-LICENCE"
cp "$src/subprojects/proxy-libintl/COPYING" "$out/share/licenses/glib/proxy-libintl-COPYING"
