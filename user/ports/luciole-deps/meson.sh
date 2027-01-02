set -eu
. "$tools_dir/meson-media.sh"
metadata liblzma 5.8.1 "-L$lib -l:liblzma.so.5"

options=
case "$package" in
libxml2)
    options="-Dpython=disabled -Diconv=disabled -Dhttp=disabled -Dreadline=disabled -Dmodules=disabled -Dzlib=enabled -Dlzma=enabled" ;;
harfbuzz)
    options="-Dtests=disabled -Dintrospection=disabled -Ddocs=disabled -Dutilities=disabled -Dglib=enabled -Dfreetype=enabled -Dgobject=disabled -Dcairo=disabled" ;;
pango)
    options="-Ddocumentation=false -Dgtk_doc=false -Dman-pages=false -Dintrospection=disabled -Dbuild-testsuite=false -Dbuild-examples=false -Dfontconfig=enabled -Dcairo=enabled -Dfreetype=enabled -Dxft=disabled -Dlibthai=disabled -Dsysprof=disabled"
    export CFLAGS="${CFLAGS:-} -Wno-unused-but-set-variable" ;;
fribidi)
    options="-Ddocs=false -Dtests=false -Ddeprecated=false -Dbin=false" ;;
gdk-pixbuf)
    options="-Dpng=enabled -Djpeg=disabled -Dgif=disabled -Dtiff=disabled -Dothers=disabled -Dintrospection=disabled -Dgtk_doc=false -Ddocs=false -Dman=false -Dtests=false -Dinstalled_tests=false -Dgio_sniffing=false" ;;
esac

meson setup --wipe target "$src" --cross-file cross.ini --prefix=/usr --libdir=lib \
    --buildtype=release -Dwrap_mode=nofallback $options
meson compile -C target -j "${AETHER_BUILD_JOBS:-4}"
meson install -C target --no-rebuild --destdir "$DESTDIR"
