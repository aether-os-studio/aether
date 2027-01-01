#!/bin/sh
# Configure the x86-64 Aether target in the prepared OpenJDK tree.
set -eu

if [ "$#" -lt 4 ]; then
    echo "usage: sh $0 <openjdk-source> <boot-jdk> <aether-sysroot> <sdk-directory> [configure-options...]" >&2
    exit 2
fi

source=$(realpath "$1")
boot_jdk=$(realpath "$2")
sysroot=$(realpath "$3")
sdk=$(realpath "$4")
shift 4

tools="$sdk/bin"
mkdir -p "$tools"
for driver in clang clang++; do
    compiler=$(command -v "$driver")
    printf '#!/bin/sh\nexec "%s" --target=x86_64-none-elf -fuse-ld=lld -nostdlib -mno-red-zone -fno-stack-protector -Qunused-arguments "$@"\n' \
        "$compiler" > "$tools/$driver"
    chmod +x "$tools/$driver"
done

cd "$source"
exec bash configure --openjdk-target=x86_64-unknown-aether \
    --with-toolchain-type=clang --with-boot-jdk="$boot_jdk" --with-sysroot="$sysroot" \
    --with-aether-sdk="$sdk" \
    CC="$tools/clang" CXX="$tools/clang++" \
    BUILD_CC="$(command -v clang)" BUILD_CXX="$(command -v clang++)" \
    --with-extra-cflags="-isystem $sdk/include -isystem $sysroot/usr/include" \
    --with-extra-cxxflags="-isystem $sdk/include/c++/v1 -isystem $sdk/include -isystem $sysroot/usr/include" \
    --with-extra-ldflags="-L$sdk/lib -L$sysroot/usr/lib -Wl,-Bdynamic -Wl,--hash-style=sysv" \
    --with-conf-name=aether-native --enable-headless-only --with-freetype=bundled \
    --disable-warnings-as-errors --with-jvm-features=-jfr,-jvmci "$@"
