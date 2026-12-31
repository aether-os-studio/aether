cp "$src/scripts/pnglibconf.h.prebuilt" pnglibconf.h
flags="-I. -I$src -DPNG_ARM_NEON_OPT=0 -DPNG_INTEL_SSE_OPT=0 -DPNG_RISCV_RVV_OPT=0"
for file in "$src"/png*.c; do
    [ "${file##*/}" != pngtest.c ] && sources "$file"
done
shared libpng16.so.16 -l:libz.so.1 -l:libm.so.1
cp "$src/png.h" "$src/pngconf.h" pnglibconf.h "$out/include/"
license LICENSE
