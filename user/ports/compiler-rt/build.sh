# A bare target need not have a hosted cross-GCC installation. Keep only
# portable arithmetic builtins, with the ABI selected by the target compiler.
flags="-I$src/lib/builtins"
for unit in clzsi2 clzdi2 ctzsi2 ctzdi2 popcountsi2 popcountdi2 paritysi2 paritydi2 \
            bswapsi2 bswapdi2 muldi3 ashldi3 ashrdi3 lshrdi3 \
            floatdidf floatundidf floatdisf floatundisf fixdfdi fixunsdfdi fixsfdi fixunssfdi \
            divdi3 udivdi3 moddi3 umoddi3 udivmoddi4; do
    sources "$src/lib/builtins/$unit.c"
done
if [ "$AETHER_ARCH" = riscv32 ]; then
    flags="$flags -fforce-enable-int128"
fi
for unit in clzti2 ctzti2 ashlti3 ashrti3 lshrti3 multi3 divti3 modti3 udivti3 umodti3 udivmodti4; do
    sources "$src/lib/builtins/$unit.c"
done
if [ "$AETHER_ARCH" != x86_64 ]; then
    for unit in fp_mode addtf3 subtf3 multf3 divtf3 comparetf2 extenddftf2 extendsftf2 \
                trunctfdf2 trunctfsf2 floatditf floatsitf floatunditf floatunsitf \
                fixtfdi fixtfsi fixunstfdi fixunstfsi; do
        sources "$src/lib/builtins/$unit.c"
    done
fi
pool_drain
"$AETHER_AR" rcs "$out/lib/libbuiltins.a" $objects
license LICENSE.TXT
