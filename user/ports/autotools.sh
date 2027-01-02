set -eu
case "$package" in
xz)
    configure_options="--disable-static --enable-shared --disable-doc --disable-nls --disable-scripts --disable-xz --disable-xzdec --disable-lzmadec --disable-lzmainfo --enable-sandbox=no" ;;
curl)
    configure_options="--with-zlib --without-ssl --without-libpsl --without-libgsasl --disable-ldap --disable-rtsp --disable-dict --disable-telnet --disable-tftp --disable-pop3 --disable-imap --disable-smb --disable-manual --disable-docs --disable-threaded-resolver" ;;
acl)
    configure_options="--disable-static --enable-shared --disable-nls --disable-rpath" ;;
libarchive)
    configure_options="--disable-static --enable-shared --disable-bsdtar --disable-bsdcat --disable-bsdcpio --disable-bsdunzip --disable-acl --without-bz2lib --without-iconv --without-lz4 --without-zstd --without-openssl --without-xml2 --without-expat --with-lzma" ;;
esac
extra_cppflags=
if [ "$package" = libarchive ]; then
    extra_cppflags="-include $inc/aether/port/spawn.h -include $inc/aether/port/readpassphrase.h"
fi
mkdir -p target
cd target
mkdir -p libc-stub
"$AETHER_AR" rcs libc-stub/libc.a
if [ "$package" = acl ]; then
    mkdir -p attr-include/attr
    extra_cppflags="-I$PWD/attr-include"
    cat > attr-include/attr/error_context.h <<'HDR'
#pragma once
struct error_context {
    void (*error)(struct error_context *, const char *, ...);
    const char *(*quote)(struct error_context *, const char *);
    void (*quote_free)(struct error_context *, const char *);
};
#ifdef ERROR_CONTEXT_MACROS
#define error(context, args...) do { \
    if ((context) && (context)->error) \
        (context)->error((context), args); \
} while (0)
#define quote(context, name) (((context) && (context)->quote) ? \
    (context)->quote((context), (name)) : (name))
#define quote_free(context, name) do { \
    if ((context) && (context)->quote_free) \
        (context)->quote_free((context), (name)); \
} while (0)
#endif
HDR
    export ac_cv_lib_attr_getxattr=yes
fi
CC="$AETHER_CC --target=$AETHER_TRIPLE --sysroot=$AETHER_SYSROOT -fuse-ld=lld -nostdlib $AETHER_BARE_CFLAGS -ffreestanding -fPIC -nostdinc -D__aether__=1 -I$inc -isystem $resource/include" \
CPPFLAGS="-I$inc -I$inc/aether/port $extra_cppflags" \
CFLAGS="-O2 -fPIC -ffreestanding -fno-stack-protector" \
    LDFLAGS="--target=$AETHER_TRIPLE --sysroot=$AETHER_SYSROOT -fuse-ld=lld -nostdlib -Wl,-e,main,--unresolved-symbols=ignore-all,--hash-style=sysv,-z,now,-z,relro,-z,max-page-size=4096,--build-id=none -L$PWD/libc-stub -L$lib -l:libport.so.1 -l:libnative.so.1 -l:libsys.so.1 -lbuiltins" \
    SKIP_WERROR_CHECK=yes "$src/configure" --host="$AETHER_TRIPLE" --prefix=/usr --libdir=/usr/lib \
    --enable-shared --disable-static $configure_options
if [ "$package" = libarchive ]; then
    sed -i 's@/\* #undef HAVE_LANGINFO_H \*/@#define HAVE_LANGINFO_H 1@' config.h
fi
if [ "$package" = curl ]; then
    make -C lib -j "${AETHER_BUILD_JOBS:-4}"
    mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include/curl" "$DESTDIR/usr/lib/pkgconfig"
    install -m755 lib/.libs/libcurl.so* "$DESTDIR/usr/lib/"
    install -m644 "$src/include/curl/"*.h "$DESTDIR/usr/include/curl/"
    install -m644 libcurl.pc "$DESTDIR/usr/lib/pkgconfig/libcurl.pc"
elif [ "$package" = acl ]; then
    sed -i 's/^libacl_la_DEPENDENCIES = exports libmisc.la/libacl_la_DEPENDENCIES = exports/' Makefile
    sed -i -e 's/^libacl_la_LIBADD = -lattr libmisc.la /libacl_la_LIBADD = libmisc.la /' \
        -e 's/^LIBS = -lattr /LIBS = /' Makefile
    make libmisc.la libacl.la -j "${AETHER_BUILD_JOBS:-4}"
    mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include/acl" "$DESTDIR/usr/include/sys" "$DESTDIR/usr/lib/pkgconfig"
    install -m755 .libs/libacl.so* "$DESTDIR/usr/lib/"
    install -m644 include/acl/*.h "$DESTDIR/usr/include/acl/"
    install -m644 include/sys/acl.h "$DESTDIR/usr/include/sys/acl.h"
    sed -i 's/^EXPORT / /' "$DESTDIR/usr/include/sys/acl.h"
    sed -i 's/^EXPORT / /' "$DESTDIR/usr/include/acl/libacl.h"
    sed -i 's/-lattr//g' libacl.pc
    install -m644 libacl.pc "$DESTDIR/usr/lib/pkgconfig/libacl.pc"
else
    make -j "${AETHER_BUILD_JOBS:-4}"
    make DESTDIR="$DESTDIR" install
fi
