baseflags=$flags
flags="$flags -Dmain=port_main"
sources upstream/clients/simple-shm.c protocol/xdg-shell-protocol.c "$recipe/os.c"
program weston-simple-shm -l:libwayland-client.so.0
flags=$baseflags
sources upstream/clients/window.c upstream/shared/matrix.c \
    upstream/shared/config-parser.c upstream/shared/option-parser.c \
    upstream/shared/file-util.c upstream/shared/process-util.c \
    upstream/shared/cairo-util.c upstream/shared/frame.c \
    upstream/shared/image-loader.c "$recipe/os.c"
for proto in xdg-shell color-management-v1 text-cursor-position \
             relative-pointer-unstable-v1 pointer-constraints-unstable-v1 \
             single-pixel-buffer-v1 tablet-unstable-v2 ivi-application viewporter; do
    sources "protocol/$proto-protocol.c"
done
pool_drain
"$AETHER_AR" rcs "$out/lib/libtoytoolkit.a" $objects
mkdir -p "$out/include/weston" "$out/include/libweston"
cp upstream/shared/cairo-util.h "$out/include/weston/"
sed '/^#include "config.h"/d; /^#include "shared\/platform.h"/d' \
    upstream/clients/window.h >"$out/include/weston/window.h"
cp upstream/include/libweston/config-parser.h upstream/include/libweston/zalloc.h "$out/include/libweston/"
objects=""
clientlibs="-ltoytoolkit -l:libwayland-client.so.0 -l:libwayland-cursor.so.0 -l:libxkbcommon.so.0 -l:libcairo.so.2 -l:libpng16.so.16 -l:libpixman-1.so.0 -l:libm.so.1"
flags="$baseflags -Dmain=port_main"
sources upstream/clients/desktop-shell.c protocol/weston-desktop-shell-protocol.c
program weston-desktop-shell $clientlibs
sources upstream/clients/terminal.c
program weston-terminal $clientlibs
