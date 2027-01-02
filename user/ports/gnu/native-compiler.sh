#!/bin/sh
set -eu

language=$1
shift
sdk=${AETHER_GNU_SYSROOT:?}
compiler=${AETHER_CC:-clang}
if [ "$language" = c++ ]; then
    compiler=${AETHER_CXX:-clang++}
fi
builtins=$("$compiler" -print-resource-dir)/include
link=yes
shared=no
for arg; do
    case "$arg" in
        -c|-S|-E|-M|-MM|-fsyntax-only|-print-*|--version|-dump*) link=no ;;
        -shared) shared=yes ;;
    esac
done
set -- --target=x86_64-none-elf -mno-red-zone -fPIC -fno-stack-protector -femulated-tls \
    -nostdinc -D__aether__=1 -isystem "$sdk/usr/include/aether/port" \
    -isystem "$sdk/usr/include" -isystem "$builtins" "$@"
if [ "$language" = c++ ]; then
    set -- -std=gnu++17 -Wno-c++11-narrowing -Wno-mismatched-tags -isystem "$sdk/usr/include/c++/v1" \
        -isystem "$sdk/usr/include/aether/cxx" "$@"
fi
if [ "$link" = yes ]; then
    if [ "$shared" = no ]; then
        set -- -Wl,-pie "$sdk/usr/lib/port-start.o" "$sdk/usr/lib/aether-entry.o" "$@"
    fi
    if [ "$language" = c++ ]; then
        set -- "$@" -lc++
    fi
    set -- "$@" -fuse-ld=lld -nostdlib -Wl,-Bdynamic,--no-dynamic-linker,--hash-style=sysv,-z,now,-z,relro,-z,max-page-size=4096 \
        -L"$sdk/usr/lib" -l:libport.so.1 -l:libm.so.1 -l:libdevice.so.1 \
        -l:libnative.so.1 -l:libsys.so.1 -lbuiltins
fi
exec "$compiler" "$@" -fPIC
