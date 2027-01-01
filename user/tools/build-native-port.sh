#!/bin/sh
set -eu

port=$1
tools_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH='' cd -- "$tools_dir/../.." && pwd)
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"

: "${AETHER_SOURCE:?}"
: "${AETHER_BUILD:?}"
: "${AETHER_SYSROOT:?}"
: "${DESTDIR:?}"

recipe="$root/user/ports/$port"
src="$AETHER_SOURCE"
build="$AETHER_BUILD"
lib="$AETHER_SYSROOT/usr/lib"
mkdir -p "$build" "$DESTDIR/bin"
flags="--target=$AETHER_BARE_TRIPLE $AETHER_BARE_CFLAGS -std=c11 -O3 -g -fPIC \
    -ffreestanding -nostdinc -fno-stack-protector -fno-builtin -fno-common \
    -ffunction-sections -fdata-sections -D__aether__=1 -DNDEBUG"
headers="-I$root/sys/include -I$root/sys/libnative/include -I$root/sys/libdevice/include \
    -isystem $("$AETHER_CC" -print-resource-dir)/include"
objects=

compile() {
    object="$build/$1.o"
    shift
    objects="$objects $object"
    pool_add "$AETHER_CC" $flags $headers -c "$@" -o "$object"
}

link() {
    "$AETHER_LD" $AETHER_PIE_FLAGS -o "$DESTDIR/bin/$1" \
        "$build/start.o" $objects -L"$lib" --as-needed \
        -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1 -lbuiltins
}

"$AETHER_CC" --target="$AETHER_BARE_TRIPLE" $AETHER_BARE_CFLAGS -c \
    "$root/sys/libsys/arch/$AETHER_ARCH/start.S" -o "$build/start.o"

case "$port" in
sqlite)
    headers="$headers -I$recipe/include -I$recipe -I$src"
    compile sqlite3 "$src/sqlite3.c" -DHAVE_STDINT_H=1 -DSQLITE_OS_OTHER=1 \
        -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_LOCALTIME -DSQLITE_OMIT_WAL \
        -DSQLITE_TEMP_STORE=3 -DSQLITE_DEFAULT_PAGE_SIZE=4096 \
        -DSQLITE_DEFAULT_MEMSTATUS=0
    for unit in vfs mutex text; do
        compile "$unit" "$recipe/$unit.c" -Wall -Wextra -Werror
    done
    pool_drain
    mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include"
    "$AETHER_AR" rcs "$DESTDIR/usr/lib/libsqlite3.a" $objects
    install -m644 "$src/sqlite3.h" "$recipe/sqlite-aether.h" "$DESTDIR/usr/include/"
    compile main "$recipe/main.c" -Wall -Wextra -Werror
    pool_drain
    link sqlite3
    ;;
nginx)
    headers="$headers -I$recipe -I$src/src/http -I$src/src/core"
    compile http_parse "$src/src/http/ngx_http_parse.c" -DNGX_AETHER=1 \
        -fno-strict-aliasing
    headers="$headers -I$root/user/ports/native-net"
    compile main "$recipe/main.c" -DNGX_AETHER=1 -Wall -Wextra -Werror
    compile net "$root/user/ports/native-net/net.c" -Wall -Wextra -Werror
    pool_drain
    link nginx
    install -Dm644 "$src/LICENSE" "$DESTDIR/usr/share/licenses/nginx/LICENSE"
    ;;
apachebench)
    headers="$headers -I$recipe -I$root/user/ports/native-net"
    compile ab "$src/support/ab.c" -Wall -Wextra -Werror
    compile main "$recipe/main.c" -Wall -Wextra -Werror
    compile net "$root/user/ports/native-net/net.c" -Wall -Wextra -Werror
    pool_drain
    link ab
    mkdir -p "$DESTDIR/usr/share/licenses/apachebench"
    install -m644 "$src/LICENSE" "$src/NOTICE" \
        "$DESTDIR/usr/share/licenses/apachebench/"
    ;;
*) exit 2 ;;
esac
