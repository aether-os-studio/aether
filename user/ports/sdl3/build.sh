work="$build/source"
rm -rf "$work"
mkdir -p "$work"
cd "$work"
cp -R "$src/src" "$src/include" .
flags="-femulated-tls -fvisibility=hidden -DNDEBUG -DSDL_BUILDING_LIBRARY -I$recipe -I$work/src -I$work/include -I$recipe/../native-media -I$recipe/../pipewire"
libraries=
if [ "${SDL_WAYLAND:-0}" = 1 ]; then
    flags="$flags -DSDL_AETHER_WAYLAND"
    libraries="-l:libwayland-client.so.0 -l:libwayland-egl.so.1 -l:libwayland-cursor.so.0"
    if [ "${SDL_WESTON:-0}" = 1 ]; then
        flags="$flags -DSDL_AETHER_WESTON -I$inc/cairo"
        libraries="--exclude-libs=libtoytoolkit.a -ltoytoolkit -l:libcairo.so.2 -l:libpng16.so.16 -l:libpixman-1.so.0 $libraries"
    fi
    scanner=$sdk/libexec/wayland-scanner
    for protocol in xdg-shell relative-pointer-unstable-v1 pointer-constraints-unstable-v1; do
        xml=$src/wayland-protocols/$protocol.xml
        "$scanner" client-header "$xml" "src/$protocol.h"
        "$scanner" private-code "$xml" "src/$protocol.c"
    done
    patch --batch -p1 -i "$recipe/wayland-vulkan.patch"
    sources "$recipe/wayland-io.c"
fi
for patch_file in "$recipe"/patches/*.patch; do
    patch --batch -p1 -i "$patch_file"
done
for file in src/*.c src/atomic/*.c src/audio/*.c src/camera/*.c src/core/*.c src/cpuinfo/*.c \
            src/events/*.c src/io/*.c src/io/generic/*.c src/filesystem/*.c src/gpu/*.c \
            src/joystick/*.c src/haptic/*.c src/hidapi/*.c src/locale/*.c src/main/*.c \
            src/main/generic/*.c src/misc/*.c src/power/*.c src/render/*.c src/render/software/*.c \
            src/sensor/*.c src/stdlib/*.c src/libm/*.c src/storage/*.c src/storage/generic/*.c \
            src/thread/*.c src/thread/generic/SDL_syscond.c src/thread/generic/SDL_sysrwlock.c \
            src/time/*.c src/timer/*.c src/video/*.c src/video/yuv2rgb/*.c \
            src/camera/dummy/*.c src/process/*.c src/process/dummy/*.c src/dialog/*.c \
            src/dialog/dummy/*.c src/tray/*.c src/tray/dummy/*.c src/misc/dummy/*.c \
            src/filesystem/dummy/SDL_sysfsops.c src/locale/dummy/*.c src/joystick/dummy/*.c \
            src/haptic/dummy/*.c src/sensor/dummy/*.c "$recipe/"*.c "$recipe/../native-media/audio.c"; do
    [ -f "$file" ] || continue
    case "$file" in */wayland-io.c) continue;; esac
    case "$file" in
        /*) sources "$file" ;;
        *) sources "$work/$file" ;;
    esac
done
shared libSDL3.so $libraries -l:libm.so.1
cp -R "$src/include/SDL3" "$out/include/"
license LICENSE.txt
