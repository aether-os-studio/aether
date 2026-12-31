# Keep the Vulkan demo independent of the OpenGL build configuration.
mkdir -p upstream/wsi
cp "$src/src/vulkan/vkgears.c" upstream/
for file in wsi.h wsi.c xcb.c; do cp "$src/src/vulkan/wsi/$file" upstream/wsi/; done
patch -s -d upstream -p1 <"$recipe/native.patch"
for shader in gear.vert gear.frag; do
    "$sdk/libexec/glslang" "$src/src/vulkan/$shader" --quiet -V -x -o "$shader.spv.h"
done
flags="-I. -Iupstream -I$inc/cairo -I$src/src/util -Dmain=port_main -DWAYLAND_SUPPORT -DXCB_SUPPORT"
sources upstream/vkgears.c upstream/wsi/*.c "$recipe/wayland.c" "$src/src/util/matrix.c"
program vkgears -l:libvulkan.so.1 -ltoytoolkit -l:libxcb.so.1 -l:libwayland-client.so.0 \
    -l:libwayland-cursor.so.0 -l:libxkbcommon.so.0 -l:libcairo.so.2 -l:libpng16.so.16 \
    -l:libpixman-1.so.0 -l:libm.so.1
sed -n '1,/^ *\*\//p' "$src/src/vulkan/vkgears.c" >"$out/share/licenses/$package/COPYING"
