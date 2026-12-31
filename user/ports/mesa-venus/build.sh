mkdir -p upstream
cp -R "$src/." upstream/
patch -s -d upstream -p1 <"$recipe/../mesa/native.patch"
cp "$recipe/renderer.c" upstream/src/virtio/vulkan/vn_renderer_aether.c
license licenses/MIT licenses/Apache-2.0 licenses/BSL-1.0

. "$tools_dir/meson-media.sh"
metadata venus-protocol 1.1.3 ""
echo "Cflags: -I$inc/venus-protocol" >>"$pc/venus-protocol.pc"
meson setup --wipe target upstream --cross-file cross.ini --prefix=/usr --libdir=lib \
    -Dplatforms=wayland,x11 -Dgallium-drivers= -Dvulkan-drivers=virtio \
    -Dglx=disabled -Dgbm=disabled -Dllvm=disabled -Dopengl=false \
    -Degl=disabled -Dgles2=disabled -Dgles1=disabled \
    -Dgallium-va=disabled -Dlmsensors=disabled -Dzstd=disabled -Dvalgrind=disabled \
    -Dshader-cache=disabled -Dxmlconfig=disabled -Dlibunwind=disabled \
    -Dwrap_mode=nofallback -Dbuildtype=release
ninja -C target -j"$AETHER_BUILD_JOBS" src/virtio/vulkan/libvulkan_virtio.so
install -Dm755 target/src/virtio/vulkan/libvulkan_virtio.so "$out/lib/libvulkan_virtio.so"
