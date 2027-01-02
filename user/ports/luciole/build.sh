set -eu
cpp_extra_args="['-fexceptions', '-frtti', '-DAETHER_LIBCXX']"
entry_flags="['-Wl,-pie,--gc-sections,--defsym=port_main=_Z4mainiPPc', '$AETHER_SYSROOT/usr/lib/port-start.o', '$AETHER_SYSROOT/usr/lib/port-entry.o']"
. "$tools_dir/meson-media.sh"
cp "$tools_dir/../patches/luciole/move_only_function.h" "$src/aether_move_only_function.h"
cp "$tools_dir/../patches/luciole/svg_rasterizer_aether.cpp" "$src/src/imaging/svg_rasterizer.cpp"
meson setup --wipe target "$src" --cross-file cross.ini --prefix=/usr --libdir=lib \
    --buildtype=release --wrap-mode=nofallback -Dtests=disabled \
    -Dnative_optimizations=false
meson compile -C target -j "${AETHER_BUILD_JOBS:-4}"
meson install -C target --no-rebuild --destdir "$DESTDIR"
