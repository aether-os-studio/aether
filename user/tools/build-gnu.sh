#!/bin/sh
set -eu

tools_dir=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$tools_dir/../.." && pwd)
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
component=$1
source=${AETHER_SOURCE:?}
build_dir=${AETHER_BUILD:?}
sdk=${AETHER_SYSROOT:?}
export AETHER_GNU_SYSROOT="$sdk"
target=x86_64-unknown-aether
build=$("$source/config.guess")
compiler="$root/user/ports/gnu/native-compiler.sh"

native_configure() {
    CC="sh $compiler c" CXX="sh $compiler c++" \
    AR="$AETHER_AR" RANLIB="${AETHER_RANLIB:-llvm-ranlib}" STRIP="$AETHER_STRIP" \
    CFLAGS="-O2 -g0" CXXFLAGS="-O2 -g0" \
        "$@"
}

host_math_configure() {
    CFLAGS="-O2 -g0 -std=gnu11" "$@"
}

binutils_configure() {
    "$@" --target="$target" --disable-werror --disable-nls --disable-gprofng \
        --disable-gdb --disable-sim --without-zstd --enable-deterministic-archives
}

gcc_configure() {
    "$@" --build="$build" --target="$target" --enable-languages=c,c++ \
        --enable-default-pie --enable-initfini-array \
        --disable-bootstrap --disable-multilib --disable-nls \
        --disable-shared --disable-threads --disable-libssp --disable-libquadmath \
        --disable-libsanitizer --disable-libgomp --disable-libatomic \
        --disable-libvtv --disable-libstdcxx --disable-fixincludes \
        --disable-lto --disable-plugin
}

build_math() (
    config=$1
    host=$2
    prefix=$3
    work=$4
    mkdir -p "$work"
    cd "$work"
    for dependency in gmp mpfr mpc; do
        mkdir -p "$dependency"
        cd "$dependency"
        case "$dependency" in
            gmp) set -- "$GNU_GMP/configure" --disable-assembly ;;
            mpfr) set -- "$GNU_MPFR/configure" --with-gmp="$prefix" --disable-thread-safe ;;
            mpc) set -- "$GNU_MPC/configure" --with-gmp="$prefix" --with-mpfr="$prefix" ;;
        esac
        "$config" "$@" --build="$build" --host="$host" --prefix="$prefix" \
            --disable-shared --enable-static
        make -j"$AETHER_BUILD_JOBS"
        make DESTDIR= install
        cd ..
    done
)

install_license() {
    install -Dm644 "$2" "$DESTDIR/usr/share/licenses/$1/${2##*/}"
}

case "$component" in
binutils)
    mkdir -p "$build_dir"
    cd "$build_dir"
    binutils_configure native_configure "$source/configure" \
        --build="$build" --host="$target" --prefix=/usr \
        --disable-shared --disable-plugins
    make -j"$AETHER_BUILD_JOBS"
    make DESTDIR="$DESTDIR" install
    rm -rf "$DESTDIR/usr/share/info" "$DESTDIR/usr/share/man"
    install_license binutils "$source/COPYING3"
    ;;
gcc)
    cross="$build_dir/cross"
    cross_bin="$cross/$target/bin"
    build_math host_math_configure "$build" "$build_dir/host-math" "$build_dir/host-math-build"
    build_math native_configure x86_64-unknown-none "$build_dir/native-math" "$build_dir/native-math-build"

    mkdir -p "$build_dir/cross-binutils"
    cd "$build_dir/cross-binutils"
    binutils_configure "$GNU_BINUTILS/configure" --prefix="$cross"
    make -j"$AETHER_BUILD_JOBS"
    make DESTDIR= install

    export PATH="$cross/bin:$PATH"
    cp "$root/user/ports/gcc/aether.h" "$source/gcc/config/aether.h"
    mkdir -p "$build_dir/cross-gcc"
    cd "$build_dir/cross-gcc"
    gcc_configure env CXX="${GNU_BUILD_CXX:-g++} -std=gnu++17" \
        CFLAGS="-O2 -g0" CXXFLAGS="-O2 -g0" "$source/configure" --prefix="$cross" \
        --with-gmp="$build_dir/host-math" --with-mpfr="$build_dir/host-math" \
        --with-mpc="$build_dir/host-math" --with-newlib --without-headers
    make -j"$AETHER_BUILD_JOBS" all-gcc all-target-libgcc

    cross_gcc="$build_dir/cross-gcc/gcc"
    cross_flags="-B$cross_gcc/ -B$cross_bin/ -B$sdk/usr/lib/ -L$sdk/usr/lib"
    gcc_version=$(cat "$source/gcc/BASE-VER")
    cross_libgcc="$build_dir/cross-gcc/$target/libgcc"
    gcc_libdir="$DESTDIR/usr/lib/gcc/$target/$gcc_version"

    mkdir -p "$build_dir/native-gcc"
    cd "$build_dir/native-gcc"
    ac_cv_c_bigendian=no gcc_configure native_configure "$source/configure" \
        --host="$target" --prefix=/usr --with-build-time-tools="$cross_bin" \
        --with-sysroot=/ --with-build-sysroot="$sdk" \
        --with-gmp="$build_dir/native-math" --with-mpfr="$build_dir/native-math" \
        --with-mpc="$build_dir/native-math"
    make -j"$AETHER_BUILD_JOBS" GCC_FOR_TARGET="$cross_gcc/xgcc $cross_flags" all-gcc
    make GCC_FOR_TARGET="$cross_gcc/xgcc $cross_flags" DESTDIR="$DESTDIR" install-gcc
    mkdir -p "$gcc_libdir"
    install -m644 "$cross_libgcc"/libgcc.a "$cross_libgcc"/libgcov.a \
        "$cross_libgcc"/crtbeginS.o "$cross_libgcc"/crtendS.o "$gcc_libdir/"
    install -m644 "$root/user/ports/gcc/driver.specs" "$gcc_libdir/driver.specs"

    mkdir -p "$build_dir/libstdcxx"
    cd "$build_dir/libstdcxx"
    cross_includes="-isystem $sdk/usr/include/aether/port -isystem $sdk/usr/include"
    CC="$cross_gcc/xgcc $cross_flags $cross_includes" \
    CXX="$cross_gcc/xg++ $cross_flags -isystem $sdk/usr/include/aether/cxx $cross_includes" \
    AR="$cross_bin/ar" RANLIB="$cross_bin/ranlib" LD="$cross_bin/ld" \
    CFLAGS="-O2 -g0" CXXFLAGS="-O2 -g0" \
        "$source/libstdc++-v3/configure" --build="$build" --host="$target" \
        --prefix=/usr --disable-shared --disable-multilib --disable-nls \
        --disable-libstdcxx-pch --with-gxx-include-dir="/usr/include/c++/$gcc_version"
    make -j"$AETHER_BUILD_JOBS"
    make DESTDIR="$DESTDIR" install
    rm -rf "$DESTDIR/usr/share/info" "$DESTDIR/usr/share/man" "$DESTDIR/usr/share/gcc-$gcc_version"
    install_license gcc "$source/COPYING3"
    install_license gcc "$source/COPYING3.LIB"
    install_license gcc "$source/COPYING.RUNTIME"
    install_license gmp "$GNU_GMP/COPYING.LESSERv3"
    install_license mpfr "$GNU_MPFR/COPYING.LESSER"
    install_license mpc "$GNU_MPC/COPYING.LESSER"
    ;;
*)
    echo "build-gnu.sh: unsupported component $component" >&2
    exit 1
    ;;
esac
