flags="-I$src/include -DFT2_BUILD_LIBRARY -DFT_CONFIG_OPTION_SYSTEM_ZLIB -DFT_CONFIG_OPTION_USE_PNG"
for file in $(sed -n '/^set(BASE_SRCS$/,/^)/s/^  \(src\/.*\.c\)$/\1/p' "$src/CMakeLists.txt"); do
    sources "$src/$file"
done
sources "$src/src/base/ftsystem.c" "$src/src/base/ftdebug.c"
shared libfreetype.so.6 -l:libpng16.so.16 -l:libz.so.1 -l:libm.so.1
cp -R "$src/include/." "$out/include/"
license LICENSE.TXT docs/FTL.TXT docs/GPLv2.TXT
