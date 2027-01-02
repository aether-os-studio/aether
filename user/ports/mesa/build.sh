# Keep the shared source cache pristine for other targets and header users.
mkdir -p upstream
cp -R "$src/." upstream/
patch -s -d upstream -p1 <"$recipe/native.patch"
sed -i "s/dep_atomic = cc.find_library('atomic')/dep_atomic = null_dep/" upstream/meson.build
sed -i "s/host_machine.system() == 'windows' or cc.has_function('clock_gettime')/host_machine.system() == 'windows' or host_machine.system() == 'aether' or cc.has_function('clock_gettime')/" upstream/meson.build
python3 - <<'PY'
from pathlib import Path

path = Path("upstream/src/util/os_misc.c")
source = path.read_text()
total_count = source.count(
    "#elif DETECT_OS_FUCHSIA\n   *size = zx_system_get_physmem();\n   return true;"
)
source = source.replace(
    "#elif DETECT_OS_FUCHSIA\n   *size = zx_system_get_physmem();\n   return true;",
    "#elif DETECT_OS_FUCHSIA\n   *size = zx_system_get_physmem();\n   return true;\n#elif DETECT_OS_AETHER\n   *size = 0;\n   return false;",
)
page_count = source.count(
    "#elif DETECT_OS_APPLE\n   *size = PAGE_SIZE;\n   return true;"
)
source = source.replace(
    "#elif DETECT_OS_APPLE\n   *size = PAGE_SIZE;\n   return true;",
    "#elif DETECT_OS_APPLE\n   *size = PAGE_SIZE;\n   return true;\n#elif DETECT_OS_AETHER\n   *size = 4096;\n   return true;",
)
if total_count != 1 or page_count != 1:
    raise SystemExit("Mesa Aether memory compatibility patch did not apply")
path.write_text(source)
PY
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
