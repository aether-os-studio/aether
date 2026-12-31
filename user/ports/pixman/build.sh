cd "$build"
p=$src/pixman
sed -e 's/@PIXMAN_VERSION_MAJOR@/0/g' -e 's/@PIXMAN_VERSION_MINOR@/46/g' \
    -e 's/@PIXMAN_VERSION_MICRO@/4/g' "$p/pixman-version.h.in" > pixman-version.h
cat > pixman-config.h <<'HEADER'
#define HAVE_GCC_VECTOR_EXTENSIONS 1
#define HAVE_BUILTIN_CLZ 1
#define HAVE_STDINT_H 1
#define HAVE_GETPAGESIZE 1
#define PACKAGE "pixman"
#define PIXMAN_NO_TLS 1
HEADER
flags="-DHAVE_CONFIG_H -I. -I$p -fvisibility=hidden"
case "$AETHER_ARCH" in
    x86_64)
        echo '#define USE_SSE2 1' >> pixman-config.h
        sources "$p/pixman-sse2.c"
        ;;
    aarch64)
        echo '#define USE_ARM_A64_NEON 1' >> pixman-config.h
        sources "$p/pixman-arm-neon.c" "$p/pixman-arma64-neon-asm.S" \
                "$p/pixman-arma64-neon-asm-bilinear.S"
        ;;
esac
for file in $(sed -n '/^pixman_files = files(/,/^)/p' "$p/meson.build" |
              sed -n "s/^ *'\(.*\.c\)',/\1/p"); do
    sources "$p/$file"
done
shared libpixman-1.so.0 -l:libm.so.1
cp "$p/pixman.h" pixman-version.h "$out/include/"
license COPYING
