# Use the upstream core, desktop protocols and renderer with a native backend.
mkdir -p upstream protocol
cp -R "$src/libweston" "$src/include" "$src/shared" "$src/frontend" \
    "$src/kiosk-shell" "$src/desktop-shell" "$src/ivi-shell" "$src/lua-shell" "$src/clients" "$src/xwayland" upstream/
patch -s -d upstream -p1 < "$recipe/native.patch"
patch -s -d upstream -p1 < "$recipe/xwm.patch"
patch -s -d upstream -p1 < "$recipe/clients.patch"
python3 "$recipe/protocols.py" "$src" "$sdk" protocol
sed -e 's/@WESTON_VERSION_MAJOR@/16/g' -e 's/@WESTON_VERSION_MINOR@/0/g' \
    -e 's/@WESTON_VERSION_MICRO@/2/g' -e 's/@WESTON_VERSION@/16.0.2/g' \
    "$src/include/libweston/version.h.in" > upstream/include/libweston/version.h
sed 's/@VCS_TAG@/16.0.2/g' "$src/libweston/git-version.h.meson" > git-version.h
# Only the format constants and input event codes are part of the wire ABI.
sed '/#include "drm.h"/c\#include <stdint.h>\ntypedef uint32_t __u32;\ntypedef uint64_t __u64;' \
    "$inc/drm/drm_fourcc.h" > drm_fourcc.h
mkdir -p linux
cp "$inc/linux/input-event-codes.h" linux/input.h
cat > config.h <<'HEADER'
#define WESTON_SHELL_CLIENT "weston-desktop-shell"
#define BUILD_LUA_SHELL 1
#define HAVE_STRCHRNUL 1
#define HAVE_BUILTIN_POPCOUNT 1
#define HAVE_BUILTIN_CLZ 1
#define HAVE_BUILTIN_BSWAP32 1
#define HAVE_UNREACHABLE 1
#define HAVE_LINUX_SYNC_FILE_H 1
#define PACKAGE_STRING "weston 16.0.2"
#define PACKAGE_VERSION "16.0.2"
#define VERSION "16.0.2"
#define BINDIR "/bin"
#define DATADIR "/usr/share"
#define LIBEXECDIR "/usr/libexec"
#define MODULEDIR "/lib/weston"
#define LIBWESTON_MODULEDIR "/lib/libweston-16"
#define CAN_OFFLOAD_COLOR_PIPELINE 0
HEADER
flags="-I. -I$inc/cairo -Iprotocol -Iupstream -Iupstream/include -Iupstream/libweston -I$out/include -I$src -I$recipe -Wno-shift-negative-value"
license COPYING
if [ "${2:-}" = clients ]; then
    . "$recipe/clients.sh"
    return
fi
vulkan_libs=
if [ "${AETHER_VULKAN:-0}" = 1 ]; then
    echo '#define ENABLE_VULKAN 1' >>config.h
    vk=upstream/libweston/renderer-vulkan
    patch -s -d upstream -p1 < "$recipe/vulkan.patch"
    for shader in "$vk/"*.vert "$vk/"*.frag; do
        name=${shader##*/}
        name=${name%.*}
        "$sdk/libexec/glslang" "$shader" --quiet --variable-name "$name" -V -x -o "$vk/$name.spv.h"
    done
    sources "$vk/"*.c
    vulkan_libs=-l:libvulkan.so.1
fi
for file in $(sed -n '/^srcs_libweston = \[/,/^\]/p' upstream/libweston/meson.build |
              sed -n "s/^[[:space:]]*'\\(.*\\.c\\)',/\\1/p"); do
    sources "upstream/libweston/$file"
done
sources upstream/libweston/desktop/*.c upstream/libweston/shell-utils/*.c \
    upstream/libweston/vertex-clipping.c \
    upstream/shared/matrix.c upstream/shared/hash.c upstream/shared/config-parser.c \
    upstream/shared/option-parser.c upstream/shared/file-util.c protocol/*.c \
    "$recipe/os.c" upstream/frontend/text-backend.c
shellflags=$flags
sed -i '/#include <dlfcn.h>/d' upstream/ivi-shell/ivi-shell.c
for shell in kiosk desktop ivi lua; do
    flags="$shellflags -Dwet_shell_init=wet_init_${shell}_shell -Dinput_panel_destroy=${shell}_input_panel_destroy"
    sources upstream/"$shell-shell/"*.c
done
flags=$shellflags
sources upstream/xwayland/window-manager.c upstream/xwayland/dnd.c \
    upstream/xwayland/selection.c upstream/shared/xcb-xwayland.c \
    upstream/shared/cairo-util.c upstream/shared/frame.c upstream/shared/image-loader.c \
    "$recipe/xwm.c"
sources "$recipe/launch.c" "$recipe/backend.c" "$recipe/input.c" "$recipe/modules.c" "$recipe/virgl.c"
shared libweston-16.so.0 $vulkan_libs -l:liblua.so.5.5 -ldrmdrv -l:libwayland-server.so.0 -l:libxkbcommon.so.0 \
       -l:libpixman-1.so.0 -l:libcairo.so.2 -l:libpng16.so.16 -l:libxcb.so.1 -l:libm.so.1
mkdir -p "$out/include/libweston"
for header in upstream/include/libweston/*.h; do
    case "${header##*/}" in config-parser.h|zalloc.h) continue ;; esac
    cp "$header" "$out/include/libweston/"
done
mkdir -p "$out/share/weston"
cp upstream/ivi-shell/ivi-layout-export.h "$out/include/"
cp "$src/data/"*.png "$out/share/weston/"
cp "$src/data/COPYING" "$out/share/licenses/$package/COPYING-data"
cp upstream/lua-shell/shell.lua "$out/share/weston/"
cp "$src/protocol/"*.xml "$out/share/weston/"
sources "$recipe/main.c"
program weston -l:libweston-16.so.0 -l:libwayland-server.so.0
