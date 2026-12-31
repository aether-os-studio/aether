cp -R "$src/." .
mkdir -p headers "$out/share/X11"
for pkg in "$XORGPROTO" "$XLIB" "$XKBFILE" "$XCVT" "$LIBMD"; do
    cp -R "$pkg/include/." headers/
done
mkdir -p fonts
cp -R "$XFONT/." fonts/
cp headers/X11/XlibConf.h.in headers/X11/XlibConf.h
for file in version-config.h xkb-config.h xwayland-config.h; do
    echo '#include "dix-config.h"' > "$file"
done
python3 "$recipe/prepare.py" "$sdk"
patch -s -p1 < "$recipe/native.patch"
flags="-I$recipe -I. -Iheaders -Ifonts -Ifonts/include -DHAVE_CONFIG_H -Wno-constant-conversion"
sources fonts/src/builtins/*.c fonts/src/bitmap/*.c fonts/src/stubs/*.c
for unit in fontaccel fontnames fontutil fontxlfd format miscutil patcache private utilbitmap reallocarray; do
    sources "fonts/src/util/$unit.c"
done
for unit in bitsource bufio defaults dirfile fileio fontdir fontfile fontscale register renderers decompress; do
    sources "fonts/src/fontfile/$unit.c"
done
cp "$LIBMD/src/sha1.c" "$XCVT/lib/libxcvt.c" .
sources sha1.c libxcvt.c
flags="$flags -Iprotocol -Iinclude -Idix -Idri3 -Ifb -Imi -Imiext/damage -Imiext/sync -Irender -Irandr -Ixfixes -IXext -IXi -Ixkb -Icomposite -Idamageext -Irecord -Ipresent -Ios -Ihw/xwayland -DHAVE_DIX_CONFIG_H -DXSERVER -Dmain=port_main -include dix-config.h"
glx_libs=""
if [ "${AETHER_GLX:-0}" = 1 ]; then
    patch -s -p1 <"$recipe/glx.patch"
    flags="$flags -Iglx -Iglx/glx_dri -DGLXEXT -DBUILD_GLX_DRI"
    sources $(sed -n -e '/^srcs_glx = \[/,/^]/p' -e '/^srcs_vnd = \[/,/^]/p' glx/meson.build |
        sed -n "s/^[[:space:]]*'\(.*\.c\)',/glx\/\1/p")
    sources Xext/hashtable.c glx/glx_dri/glxdricommon.c glx/glx_dri/glxdriswrast.c
    glx_libs="-l:libGL.so.1 -l:libgallium_dri.so"
fi
sources $(cat units) protocol/*.c "$recipe/transport.c" "$recipe/aether-image.c"
program Xwayland $glx_libs -ldrmdrv -l:libwayland-client.so.0 -l:libpixman-1.so.0 -l:libm.so.1
license COPYING
cp "$XORGPROTO"/COPYING-* "$out/share/licenses/$package/"
for pkg in "$XLIB" "$XFONT" "$XKBFILE" "$XCVT" "$LIBMD"; do
    cp "$pkg/COPYING" "$out/share/licenses/$package/COPYING-${pkg##*/}"
done
xkbcomp -w 0 -I -I"$sdk/share/xkeyboard-config-2" -xkm "$recipe/default.xkb" "$out/share/X11/default.xkm"
