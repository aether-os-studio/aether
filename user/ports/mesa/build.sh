# Keep the shared source cache pristine for other targets and header users.
mkdir -p upstream
cp -R "$src/." upstream/
patch -s -d upstream -p1 <"$recipe/native.patch"
cp "$recipe/virgl.c" upstream/src/gallium/drivers/virgl/aether.c
cp "$recipe/xcb-image.h" upstream/src/loader/aether_xcb.h
license licenses/MIT licenses/Apache-2.0 licenses/BSL-1.0 licenses/SGI-B-2.0

. "$tools_dir/meson-media.sh"
meson setup --wipe target upstream --cross-file cross.ini --prefix=/usr --libdir=lib \
    -Dplatforms=wayland,x11 -Dgallium-drivers=softpipe,virgl -Dunversion-libgallium=true \
    -Dglx=dri -Dgbm=disabled -Dllvm=disabled -Dvulkan-drivers='' \
    -Degl=enabled -Dgles2=enabled -Dgles1=enabled -Dopengl=true \
    -Dgallium-va=disabled -Dlmsensors=disabled -Dzstd=disabled -Dvalgrind=disabled \
    -Dshader-cache=disabled -Dxmlconfig=disabled -Dlibunwind=disabled \
    -Dwrap_mode=nofallback -Dbuildtype=release
ninja -C target -j"$AETHER_BUILD_JOBS"
meson install -C target --no-rebuild --destdir "$DESTDIR"
