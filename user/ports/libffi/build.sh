case "$AETHER_ARCH" in
    x86_64) target=X86_64; cpu=x86; arch_sources="ffi64.c unix64.S ffiw64.c win64.S" ;;
    aarch64) target=AARCH64; cpu=aarch64; arch_sources="ffi.c sysv.S" ;;
    riscv*) target=RISCV; cpu=riscv; arch_sources="ffi.c sysv.S" ;;
esac
sed -e "s/@TARGET@/$target/g" -e 's/@HAVE_LONG_DOUBLE@/1/g' \
    -e 's/@FFI_EXEC_TRAMPOLINE_TABLE@/0/g' -e 's/@VERSION@/3.8.3/g' \
    -e 's/@FFI_VERSION_STRING@/3.8.3/g' -e 's/@FFI_VERSION_NUMBER@/30803/g' \
    "$src/include/ffi.h.in" > ffi.h
cp "$src/src/$cpu/ffitarget.h" .
cat > fficonfig.h <<'HEADER'
#define HAVE_ALLOCA_H 1
#define HAVE_MEMCPY 1
#ifndef __ASSEMBLER__
#include <string.h>
#endif
#define HAVE_AS_CFI_PSEUDO_OP 1
#define HAVE_AS_X86_PCREL 1
#define HAVE_AS_X86_64_UNWIND_SECTION_TYPE 1
#define HAVE_HIDDEN_VISIBILITY_ATTRIBUTE 1
#define SIZEOF_SIZE_T __SIZEOF_SIZE_T__
#define SIZEOF_LONG_DOUBLE __SIZEOF_LONG_DOUBLE__
#define SIZEOF_DOUBLE __SIZEOF_DOUBLE__
#define SIZEOF_LONG __SIZEOF_LONG__
HEADER
sed -n '/^#ifdef HAVE_HIDDEN_VISIBILITY_ATTRIBUTE/,$p' "$src/fficonfig.h.in" >> fficonfig.h
flags="-I. -I$src/include -I$src/src/$cpu -fvisibility=hidden"
sources "$src/src/prep_cif.c" "$src/src/types.c"
for file in $arch_sources; do
    sources "$src/src/$cpu/$file"
done
if [ "$AETHER_ARCH" = x86_64 ]; then
    sources "$recipe/closures-aether.c"
fi
pool_drain
rm -f "$out/lib/libffi-call.a"
"$AETHER_AR" rcs "$out/lib/libffi-call.a" $objects
cp ffi.h ffitarget.h "$out/include/"
mkdir -p "$out/lib/pkgconfig"
cat > "$out/lib/pkgconfig/libffi.pc" <<'PC'
prefix=/usr
libdir=${prefix}/lib
includedir=${prefix}/include

Name: libffi
Description: Foreign Function Interface library
Version: 3.8.3
Libs: -L${libdir} -lffi-call
Cflags: -I${includedir}
PC
license LICENSE
