#!/bin/sh
set -eu

if [ "$#" -ne 8 ]; then
    echo "usage: sh $0 <lwjgl-source> <jspecify.jar> <jdk> <sdk> <sysroot> <libffi> <freetype> <output>" >&2
    exit 2
fi
source=$(realpath "$1")
annotations=$(realpath "$2")
jdk=$(realpath "$3")
sdk=$(realpath "$4")
sysroot=$(realpath "$5")
ffi=$(realpath "$6")
freetype=$(realpath "$7")
out=$(realpath -m "$8")
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
AETHER_ARCH=x86_64
. "$recipe/../../tools/toolchain.sh" "$AETHER_ARCH"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
trap 'exit 1' HUP INT TERM

modules="core jemalloc opengl egl stb freetype openal vulkan vma sdl shaderc spvc"
mkdir -p "$work/modules/lwjgl" "$out/lib" "$out/share/java" "$out/share/licenses/lwjgl"
for module in $modules; do
    cp -R "$source/modules/lwjgl/$module" "$work/modules/lwjgl/"
done
for patch_file in "$recipe"/patches/*.patch; do
    patch --batch --forward -d "$work" -p1 -i "$patch_file"
done
cd "$work/modules/lwjgl"
cp -R "$recipe/src/." core/src/

# Keep each module in its own jar so callers can choose the graphics bindings.
for module in $modules; do
    name=lwjgl
    if [ "$module" != core ]; then name=lwjgl-$module; fi
    find "$module/src/main" "$module/src/generated" -path '*/java/*.java' > "$work/$module.list"
    mkdir -p "$work/$module"
    "${JAVAC:-javac}" -encoding UTF-8 -cp "$annotations:$work/core:$work/vulkan" \
        -d "$work/$module" @"$work/$module.list"
    printf 'Implementation-Title: %s\nImplementation-Vendor: lwjgl.org\nSpecification-Version: 3.4.3\nImplementation-Version: aether\n' \
        "$name" > "$work/manifest"
    "${JAR:-jar}" --create --file "$out/share/java/$name.jar" \
        --manifest "$work/manifest" -C "$work/$module" .
done

compile_module() (
    name=$1
    shift
    mkdir "$work/$name"
    extra=
    if [ "$name" = liblwjgl_freetype ]; then
        extra=-DFT2_BUILD_LIBRARY
    fi
    for file do
        case "$file" in */org_lwjgl_opengl_WGL.c) continue ;; esac
        pool_add "$sdk/bin/clang" -std=gnu11 -O2 -fPIC -femulated-tls -D__aether__=1 \
            -DLWJGL_AETHER -DNDEBUG -include alloca.h $extra -I"$freetype/include" \
            -Icore/src/main/c -Iopengl/src/main/c -Istb/src/main/c \
            -I"$ffi/include" -I"$jdk/include" -I"$jdk/include/aether" \
            -isystem "$sdk/include" -isystem "$sysroot/usr/include" \
            -c "$file" -o "$work/$name/${file##*/}.o"
    done
    pool_drain
    ld.lld -shared -z defs -z now -z relro --hash-style=sysv -soname "$name.so" \
        -o "$out/lib/$name.so" "$work/$name/"*.o "$ffi/lib/libffi-call.a" \
        -L"$sdk/lib" -L"$sysroot/usr/lib" --as-needed \
        -l:libaether-c.so.1 -l:libm.so.1 -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1
)
compile_module liblwjgl core/src/main/c/common_tools.c core/src/main/c/aether_library.c \
    core/src/main/c/org_lwjgl_system_MemoryUtil.c core/src/main/c/org_lwjgl_system_ThreadLocalUtil.c \
    core/src/main/c/org_lwjgl_system_Upcalls.c core/src/generated/c/*.c
compile_module liblwjgl_opengl opengl/src/generated/c/*.c
compile_module liblwjgl_stb stb/src/generated/c/*.c
set -- "$freetype/src/base/ftsystem.c" "$freetype/src/base/ftdebug.c"
for file in $(sed -n '/^set(BASE_SRCS$/,/^)/s/^  \(src\/.*\.c\)$/\1/p' "$freetype/CMakeLists.txt"); do
    set -- "$@" "$freetype/$file"
done
compile_module liblwjgl_freetype "$@"
cp "$freetype/docs/FTL.TXT" "$out/share/licenses/lwjgl/"
cp "$source/LICENSE.md" "$out/share/licenses/lwjgl/"
cp -R "$ffi/share/licenses/libffi" "$out/share/licenses/"
