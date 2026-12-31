#!/bin/sh
# A private QEMU render server and Mesa Dozen ICD for a WSL2 host.
# Build with host tools. Never add host headers to the target sysroot.
set -eu
port=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$port/../../.." && pwd)
sdk=${1:?expected the guest sysroot}
shift
mesa=$(python3 "$root/user/tools/bootstrap-lists.py" source-path mesa)
cache=${AETHER_HOST_SRC:-$root/build/host-src}
build=${AETHER_VENUS_PREFIX:-$root/build/host/venus}
jobs=${AETHER_BUILD_JOBS:-$(nproc)}
triple=$(cc -dumpmachine)
prefix=$build/headers/usr
libs=$prefix/lib/$triple
icd=$build/mesa/src/microsoft/vulkan/dzn_devenv_icd.x86_64.json
server=$build/renderer/server/virgl_render_server
inputs=$(sha256sum "$port/build.sh" "$port/wsl.patch" "$mesa/meson.build")

fetch() {
    file=$cache/${1##*/}
    if [ ! -f "$file" ]; then
        curl -fsSL --retry 3 "https://deb.debian.org/debian/pool/main/$1" -o "$file.part"
        echo "$2  $file.part" | sha256sum -c -
        mv "$file.part" "$file"
    fi
    echo "$2  $file" | sha256sum -c -
}

headers() {
    if pkg-config --exists "$1"; then
        return
    fi
    fetch "$2" "$3"
    dpkg-deb -x "$file" "$build/headers"
    sed -i "s|^prefix=/usr|prefix=$prefix|" "$libs/pkgconfig/$4.pc"
    if [ -n "${5:-}" ]; then
        soname=$(cc -print-file-name="$5")
        test -f "$soname"
        ln -sf "$soname" "$libs/${5%.*}"
    fi
}

prepare() {
    if [ -x "$server" ] && [ -f "$icd" ] && [ -f "$build/inputs" ] &&
        [ "$(cat "$build/inputs")" = "$inputs" ]; then
        return
    fi
    echo "Building the WSL Vulkan renderer for QEMU"
    mkdir -p "$cache" "$build/bin"
    headers 'DirectX-Headers >= 1.619.1' \
        d/directx-headers/directx-headers-dev_1.620.2-1_amd64.deb \
        f08b9975d17df146a727996e5878ec09ebfd727fe6bddc07059743b9f7b43ee8 DirectX-Headers
    headers 'libdrm >= 2.4.109' \
        libd/libdrm/libdrm-dev_2.4.134-3_amd64.deb \
        4605c11c139bab94a0ef336e12b5680861dd17bf76654a3955e137a05dc32be8 libdrm libdrm.so.2
    headers 'epoxy >= 1.5.4' \
        libe/libepoxy/libepoxy-dev_1.5.10-2_amd64.deb \
        c53e04d0ef7348542b4e94ddc373a3791304e56b4a78cd72c72ec0cc86e40a44 epoxy libepoxy.so.0
    if [ -f "$libs/pkgconfig/epoxy.pc" ]; then
        # libepoxy provides its own EGL declarations and resolves EGL dynamically.
        sed -i '/^Requires.private:/d' "$libs/pkgconfig/epoxy.pc"
    fi
    export PKG_CONFIG_PATH="$libs/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    ln -sf "$sdk/usr/libexec/glslang" "$build/bin/glslangValidator"
    export PATH="$build/bin:$PATH"
    fetch v/virglrenderer/virglrenderer_1.3.0.orig.tar.bz2 \
        088040d130eaa0458a978fe7867fbfb1fcf1fdff52bf3b27a00658828bc4189f
    mkdir -p "$build/virglrenderer"
    tar -xf "$file" -C "$build/virglrenderer" --strip-components=1
    patch -s -d "$build/virglrenderer" -p1 <"$port/wsl.patch"
    meson setup --reconfigure "$build/renderer" "$build/virglrenderer" \
        -Ddefault_library=static -Dplatforms= -Dvenus=true \
        -Dbuildtype=release -Dwrap_mode=nofallback
    ninja -C "$build/renderer" -j"$jobs" server/virgl_render_server
    meson setup --reconfigure "$build/mesa" "$mesa" \
        -Dplatforms= -Dvulkan-drivers=microsoft-experimental -Dgallium-drivers= \
        -Dgbm=disabled -Dglx=disabled -Dopengl=false -Degl=disabled \
        -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled \
        -Dbuildtype=release -Dwrap_mode=nofallback
    ninja -C "$build/mesa" -j"$jobs" src/microsoft/vulkan/libvulkan_dzn.so \
        src/microsoft/vulkan/dzn_devenv_icd.x86_64.json
    test -f "$icd"
    printf '%s\n' "$inputs" > "$build/inputs"
}

mkdir -p "$build"
(
    flock 9
    prepare
) 9>"$build/lock"
export LD_LIBRARY_PATH="/usr/lib/wsl/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export VK_DRIVER_FILES="$icd"
export RENDER_SERVER_EXEC_PATH="$server"
exec "$@"
