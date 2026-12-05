#!/bin/sh
# Install NVIDIA's OpenGL, EGL, GBM and Vulkan userspace from the driver release.
# GLVND, the Vulkan loader and Mesa's libgbm come from the distribution.
set -eu

: "${AETHER_SOURCE:?AETHER_SOURCE must name the NVIDIA installer source}"
: "${AETHER_BUILD:?AETHER_BUILD must be set}"
: "${AETHER_NVIDIA_SOURCE:?AETHER_NVIDIA_SOURCE must name the NVIDIA kernel module source}"
: "${DESTDIR:?DESTDIR must be set}"
READELF="${AETHER_READELF:-llvm-readelf}"

version=$(sed -n 's/^NVIDIA_VERSION[[:space:]]*=[[:space:]]*//p' "$AETHER_NVIDIA_SOURCE/version.mk")
test -n "$version"
mkdir -p "$AETHER_BUILD"
AETHER_BUILD=$(cd "$AETHER_BUILD" && pwd)
extracted="$AETHER_BUILD/extracted"
rm -rf "$extracted"
sh "$AETHER_SOURCE/driver.run" --extract-only --target "$extracted"

lib="$DESTDIR/usr/lib"
share="$DESTDIR/usr/share"
mkdir -p "$lib" "$lib/gbm" "$DESTDIR/usr/bin" "$share/nvidia" \
    "$share/glvnd/egl_vendor.d" "$share/egl/egl_external_platform.d" \
    "$share/vulkan/icd.d" "$share/vulkan/implicit_layer.d" \
    "$share/licenses/nvidia-userspace"

soname() {
    "$READELF" -d "$1" | sed -n 's/.*(SONAME).*\[\(.*\)\]$/\1/p'
}

# Settings panels, CUDA (and the layer needing it), video and Xorg need UVM or X.
skipped() {
    case "$1" in
    libnvidia-gtk*|libcuda*|libnvcuvid*|\
    libnvidia-encode*|libnvidia-opticalflow*|libnvidia-ptxjitcompiler*|\
    libnvidia-nvvm*|libnvidia-cfg*|libnvidia-fbc*|libnvoptix*|\
    libnvidia-pkcs11*|libnvidia-ngx*|libcudadebugger*|libglxserver_nvidia*|\
    libnvidia-sandboxutils*|libnvidia-api*|libnvidia-opencl*|libnvidia-imex*|libnvidia-fmdrv*|\
    libnvidia-tileiras*|libnvidia-present*)
        return 0 ;;
    esac
    return 1
}

count=0
for path in "$extracted"/*.so.*; do
    [ -f "$path" ] && [ ! -L "$path" ] || continue
    name=$(basename "$path")
    case "$name" in
    libnvidia-*|libGLX_nvidia.*|libEGL_nvidia.*|libGLESv2_nvidia.*|\
    libGLESv1_CM_nvidia.*) ;;
    *) continue ;;
    esac
    skipped "$name" && continue
    install -m 0755 "$path" "$lib/$name"
    count=$((count + 1))
    # The loader looks a library up by its soname; a bare .so is for linking.
    so=$(soname "$path")
    if [ -n "$so" ] && [ "$so" != "$name" ]; then
        ln -sf "$name" "$lib/$so"
    fi
    base="${name%%.so.*}.so"
    [ -e "$lib/$base" ] || ln -sf "${so:-$name}" "$lib/$base"
done
if [ "$count" -eq 0 ]; then
    echo "nvidia-userspace: no libraries found in the driver release" >&2
    exit 1
fi

# Mesa's libgbm loads `<drm driver name>_gbm.so` for a card it does not drive.
allocator=$(cd "$lib" && ls libnvidia-allocator.so.* 2>/dev/null | head -n 1)
if [ -n "$allocator" ]; then
    so=$(soname "$lib/$allocator")
    ln -sf "../${so:-$allocator}" "$lib/gbm/nvidia-drm_gbm.so"
fi

install_json() {
    # $1: name in the release, $2: destination directory
    if [ -f "$extracted/$1" ]; then
        install -m 0644 "$extracted/$1" "$2/$1"
    fi
}
install_json 10_nvidia.json "$share/glvnd/egl_vendor.d"
for file in "$extracted"/*_nvidia_*.json; do
    [ -f "$file" ] || continue
    install -m 0644 "$file" "$share/egl/egl_external_platform.d/$(basename "$file")"
done
# Older releases ship the Vulkan ICD as a template naming its library.
if [ -f "$extracted/nvidia_icd.json" ]; then
    install -m 0644 "$extracted/nvidia_icd.json" "$share/vulkan/icd.d/nvidia_icd.json"
elif [ -f "$extracted/nvidia_icd.json.template" ]; then
    sed 's/__NV_VK_ICD__/libGLX_nvidia.so.0/' "$extracted/nvidia_icd.json.template" \
        >"$share/vulkan/icd.d/nvidia_icd.json"
fi
# Only advertise layers whose implementation ships in this package. NvPresent
# depends on CUDA, which is a separate userspace component.
if [ -f "$extracted/nvidia_layers.json" ]; then
    python3 - "$extracted/nvidia_layers.json" "$lib" "$share/vulkan/implicit_layer.d" <<'PYTHON'
import json
from pathlib import Path
import sys

source, libraries, destination = map(Path, sys.argv[1:])
manifest = json.loads(source.read_text())
manifest["layers"] = [layer for layer in manifest["layers"]
                      if (libraries / layer["library_path"]).is_file()]
if manifest["layers"]:
    (destination / source.name).write_text(json.dumps(manifest, indent=4) + "\n")
PYTHON
fi
for file in nvidia-application-profiles-"$version"-rc \
    nvidia-application-profiles-"$version"-key-documentation; do
    if [ -f "$extracted/$file" ]; then
        install -m 0644 "$extracted/$file" "$share/nvidia/$file"
    fi
done
# nvidia-smi only needs RM, and is the first thing to try on new hardware.
if [ -f "$extracted/nvidia-smi" ]; then
    install -m 0755 "$extracted/nvidia-smi" "$DESTDIR/usr/bin/nvidia-smi"
fi
cp "$extracted/LICENSE" "$share/licenses/nvidia-userspace/"
