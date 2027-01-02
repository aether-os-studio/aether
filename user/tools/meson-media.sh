# Meson must probe only Aether headers and libraries, even for a native CPU.
pc=$build/pkgconfig
mkdir -p "$pc"
metadata() {
    cat > "$pc/$1.pc" <<PC
prefix=$sdk
libdir=$lib
includedir=$inc
pkgdatadir=$sdk/share/$1
Name: $1
Description: Aether $1
Version: $2
Libs: $3
PC
}
metadata wayland-client 1.26.0 "-L$lib -l:libwayland-client.so.0"
metadata wayland-cursor 1.26.0 "-L$lib -l:libwayland-cursor.so.0"
metadata wayland-server 1.26.0 "-L$lib -l:libwayland-server.so.0"
metadata glib-2.0 2.86.3 "-L$lib -l:libglib-2.0.so.0"
printf 'Cflags: -I%s/glib-2.0 -I%s/glib-2.0/include\n' "$inc" "$lib" >> "$pc/glib-2.0.pc"
printf 'glib_mkenums=%s/bin/glib-mkenums\nglib_genmarshal=%s/bin/glib-genmarshal\n' "$sdk" "$sdk" >> "$pc/glib-2.0.pc"
metadata gobject-2.0 2.86.3 "-L$lib -l:libgobject-2.0.so.0"
metadata gmodule-2.0 2.86.3 "-L$lib -l:libgmodule-2.0.so.0"
metadata gmodule-no-export-2.0 2.86.3 "-L$lib -l:libgmodule-2.0.so.0"
printf 'gmodule_supported=true\n' >> "$pc/gmodule-2.0.pc"
printf 'gmodule_supported=true\n' >> "$pc/gmodule-no-export-2.0.pc"
printf 'Cflags: -I%s/glib-2.0 -I%s/glib-2.0/include\n' "$inc" "$lib" >> "$pc/gobject-2.0.pc"
metadata gio-2.0 2.86.3 "-L$lib -l:libgio-2.0.so.0 -l:libgobject-2.0.so.0"
metadata gio-unix-2.0 2.86.3 "-L$lib -l:libgio-2.0.so.0"
printf 'Cflags: -I%s/gio-unix-2.0\n' "$inc" >> "$pc/gio-unix-2.0.pc"
metadata freetype2 12.0.6 "-L$lib -l:libfreetype.so.6"
metadata fontconfig 2.19.0 "-L$lib -l:libfontconfig.so.1"
metadata cairo 1.18.6 "-L$lib -l:libcairo.so.2"
printf 'Cflags: -I%s/cairo\n' "$inc" >> "$pc/cairo.pc"
metadata cairo-ft 1.18.6 "-L$lib -l:libcairo.so.2"
printf 'Cflags: -I%s/cairo\n' "$inc" >> "$pc/cairo-ft.pc"
metadata libpng 1.6.59 "-L$lib -l:libpng16.so.16"
metadata libpng16 1.6.59 "-L$lib -l:libpng16.so.16"
metadata libcurl 8.14.1 "-L$lib -l:libcurl.so.4"
printf 'Cflags: -I%s/curl\n' "$inc" >> "$pc/libcurl.pc"
metadata libxml-2.0 2.14.6 "-L$lib -l:libxml2.so.16"
printf 'Cflags: -I%s/libxml2\n' "$inc" >> "$pc/libxml-2.0.pc"
metadata gdk-pixbuf-2.0 2.42.12 "-L$lib -l:libgdk_pixbuf-2.0.so.0"
printf 'Cflags: -I%s/gdk-pixbuf-2.0\n' "$inc" >> "$pc/gdk-pixbuf-2.0.pc"
metadata xkbcommon 1.13.3 "-L$lib -l:libxkbcommon.so.0"
metadata libarchive 3.8.1 "-L$lib -l:libarchive.so.13"
metadata libacl 2.3.2 "-L$lib -l:libacl.so.1"
metadata liblzma 5.8.1 "-L$lib -l:liblzma.so.5"
metadata libwebp 1.5.0 "-L$lib -l:libwebp.so.7"
metadata libwebpdemux 1.5.0 "-L$lib -l:libwebpdemux.so.2"
metadata librsvg-2.0 2.60.0 ""
metadata tomlplusplus 3.4.0 ""
printf 'Cflags: -I%s\n' "$inc" >> "$pc/tomlplusplus.pc"
metadata nlohmann_json 3.12.0 ""
printf 'Cflags: -I%s\n' "$inc" >> "$pc/nlohmann_json.pc"
metadata harfbuzz 11.2.1 "-L$lib -l:libharfbuzz.so.0"
printf 'Cflags: -I%s/harfbuzz\n' "$inc" >> "$pc/harfbuzz.pc"
metadata fribidi 1.0.16 "-L$lib -l:libfribidi.so.0"
printf 'Cflags: -I%s/fribidi\n' "$inc" >> "$pc/fribidi.pc"
metadata pango 1.56.4 "-L$lib -l:libpango-1.0.so.0"
printf 'Cflags: -I%s/pango-1.0\n' "$inc" >> "$pc/pango.pc"
metadata pangocairo 1.56.4 "-L$lib -l:libpangocairo-1.0.so.0"
printf 'Cflags: -I%s/pango-1.0\n' "$inc" >> "$pc/pangocairo.pc"
metadata pangoft2 1.56.4 "-L$lib -l:libpangoft2-1.0.so.0"
printf 'Cflags: -I%s/pango-1.0\n' "$inc" >> "$pc/pangoft2.pc"
metadata wayland-egl-backend 4.0.0 ""
metadata wayland-egl 1.26.0 "-L$lib -l:libwayland-egl.so.1"
metadata egl 1.5 "-L$lib -l:libEGL.so.1"
printf 'Cflags: -I%s/EGL\n' "$inc" >> "$pc/egl.pc"
metadata glesv2 3.2 "-L$lib -l:libGLESv2.so.2"
printf 'Cflags: -I%s/GLES2 -I%s/GLES3\n' "$inc" "$inc" >> "$pc/glesv2.pc"
metadata wayland-protocols 1.50 ""
metadata expat 2.11.0 "-L$lib -l:libexpat.so.1"
metadata dbus-1 1.16.2 "-L$lib -l:libdbus-1.so.3"
printf 'Cflags: -I%s/dbus-1.0\n' "$inc" >> "$pc/dbus-1.pc"
metadata zlib 1.3.2 "-L$lib -l:libz.so.1"
metadata x11 1.8.14 "-L$lib -l:libX11.so.6"
metadata x11-xcb 1.8.14 "-L$lib -l:libX11-xcb.so.1 -l:libX11.so.6"
metadata xext 1.3.7 "-L$lib -l:libXext.so.6"
metadata xxf86vm 1.1.7 "-L$lib -l:libXxf86vm.so.1"
metadata glproto 1.4.17 ""
for protocol in xcb xcb-randr xcb-glx xcb-shm xcb-xfixes xcb-dri3 xcb-present; do
    metadata "$protocol" 1.17.0 "-L$lib -l:libxcb.so.1"
done

abi_flags=
for opt in $AETHER_BARE_CFLAGS; do
    abi_flags="$abi_flags '$opt',"
done

# Meson's link probes also pass c_args or cpp_args. Re-select the dynamic
# linker toolchain after the bare target flags and search only the Aether SDK.
cat > cross.ini <<CROSS
[constants]
toolchain = ['--target=$AETHER_TRIPLE', '--sysroot=$AETHER_SYSROOT', '--gcc-toolchain=$AETHER_SYSROOT', '-fuse-ld=lld', '-nostdlib', '-Qunused-arguments']
compile = ['--target=$AETHER_BARE_TRIPLE', $abi_flags '-ffreestanding', '-fPIC', '-nostdinc', '-fno-stack-protector', '-fno-strict-aliasing', '-ffunction-sections', '-fdata-sections', '-femulated-tls', '-D_GNU_SOURCE=1', '-D__aether__=1']
headers = ['-I$inc', '-I$resource/include']
link = ['--target=$AETHER_TRIPLE', '-Wl,--no-dynamic-linker,--hash-style=sysv,-z,now,-z,relro,-z,max-page-size=4096,--build-id=none'] + ${entry_flags:-[]} + ['-L$lib', '-L' + '$(dirname "$AETHER_BUILTINS")', '-l:libport.so.1', '-l:libnative.so.1', '-l:libsys.so.1', '-l:libm.so.1', '-lregex', '-lbuiltins', '-l:libgcc.a']
[binaries]
c = ['sh', '$tools_dir/meson-compiler.sh', '$AETHER_CC'] + toolchain
cpp = ['sh', '$tools_dir/meson-compiler.sh', '$AETHER_CXX'] + toolchain
ar = '$AETHER_AR'
strip = '$AETHER_STRIP'
pkg-config = 'pkg-config'
glslangValidator = '$sdk/libexec/glslang'
wayland-scanner = '$sdk/libexec/wayland-scanner'
[properties]
needs_exe_wrapper = true
pkg_config_libdir = '$pc'
[host_machine]
system = 'aether'
cpu_family = '$AETHER_ARCH'
cpu = '$AETHER_ARCH'
endian = 'little'
[built-in options]
c_args = compile + ['-Wno-unused-but-set-variable', '-Wno-unused-but-set-global', '-Wno-unused-const-variable', '-Wno-unused-variable', '-I$inc/aether/port'] + headers
cpp_args = compile + ${cpp_extra_args:-['-fno-exceptions', '-fno-rtti']} + ['-I$inc/c++/v1', '-I$inc/aether/cxx', '-I$inc/aether/port'] + headers
c_link_args = link
cpp_link_args = ['-lc++'] + link
CROSS
export PKG_CONFIG_PATH=$pc PKG_CONFIG_LIBDIR=$pc
