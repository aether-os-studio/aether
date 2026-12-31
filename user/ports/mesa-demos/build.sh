mkdir -p upstream
cp -R "$src/." upstream/
patch -s -d upstream -p1 <"$recipe/native.patch"
patch -s -d upstream/src/egl/eglut -p1 <"$recipe/eglut.patch"
cp "$recipe/eglut-wayland.c" upstream/src/egl/eglut/eglut_wayland.c
entry_flags="['-Wl,-pie,--no-dynamic-linker,--gc-sections,--defsym=port_main=main', '$lib/port-start.o', '$lib/port-entry.o']"
. "$tools_dir/meson-media.sh"
metadata gl 1.2 "-L$lib -l:libGL.so.1"
metadata glx 1.4 "-L$lib -l:libGL.so.1"
metadata glu 9.0.3 "-L$lib -l:libGLU.so.1"
metadata glut 3.8.0 "-L$lib -l:libglut.so.3"
metadata egl 1.5 "-L$lib -l:libEGL.so.1"
metadata glesv1_cm 1.1 "-L$lib -l:libGLESv1_CM.so.1"
metadata glesv2 3.1 "-L$lib -l:libGLESv2.so.2"
metadata weston-toolkit 16.0.2 "-L$lib -ltoytoolkit -l:libwayland-egl.so.1 -l:libwayland-client.so.0 -l:libwayland-cursor.so.0 -l:libxkbcommon.so.0 -l:libcairo.so.2 -l:libpng16.so.16 -l:libpixman-1.so.0"
echo "Cflags: -I$inc/cairo" >>"$pc/weston-toolkit.pc"
meson setup --wipe target upstream --cross-file cross.ini --prefix=/usr --libdir=lib \
   -Dwith-system-data-files=true -Dglut=enabled -Dx11=enabled -Dwayland=enabled \
   -Dgles1=enabled -Dgles2=enabled -Degl=enabled -Dlibdrm=disabled -Dosmesa=disabled \
   -Dvulkan=disabled -Dbuildtype=release -Dwrap_mode=nofallback
ninja -C target -j"$AETHER_BUILD_JOBS"
python3 "$recipe/install.py" target "$out"
for file in src/egl/eglut/eglut.c src/egl/opengles2/es2gears.c \
            src/xdemos/glxgears.c src/demos/gears.c; do
    sed -n '1,/^ *\*\//p' "$src/$file" >"$out/share/licenses/$package/${file##*/}"
done
