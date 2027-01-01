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
metadata wayland-server 1.26.0 "-L$lib -l:libwayland-server.so.0"
metadata wayland-egl-backend 4.0.0 ""
metadata wayland-protocols 1.50 ""
metadata expat 2.11.0 "-L$lib -l:libexpat.so.1"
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
link = ['--target=$AETHER_TRIPLE', '-Wl,--no-dynamic-linker,--hash-style=sysv,-z,now,-z,relro,-z,max-page-size=4096,--build-id=none'] + ${entry_flags:-[]} + ['-L$lib', '-l:libport.so.1', '-l:libnative.so.1', '-l:libsys.so.1', '-l:libm.so.1', '-lregex', '-lbuiltins']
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
c_args = compile + ['-I$inc/aether/port'] + headers
cpp_args = compile + ['-fno-exceptions', '-fno-rtti', '-I$inc/c++/v1', '-I$inc/aether/cxx'] + headers
c_link_args = link
cpp_link_args = ['-lc++'] + link
CROSS
export PKG_CONFIG_PATH=$pc PKG_CONFIG_LIBDIR=$pc
