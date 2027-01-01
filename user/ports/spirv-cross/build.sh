license LICENSE
cp -R "$src/LICENSES" "$out/share/licenses/$package/"
cp "$src"/spirv*.cpp .
patch -s -p1 < "$recipe/native.patch"
flags="-I$src -fvisibility=hidden -DSPIRV_CROSS_EXCEPTIONS_TO_ASSERTIONS
    -DSPVC_EXPORT_SYMBOLS -DSPIRV_CROSS_C_API_GLSL=1 -DSPIRV_CROSS_C_API_HLSL=1
    -DSPIRV_CROSS_C_API_CPP=1 -DSPIRV_CROSS_C_API_MSL=1 -DSPIRV_CROSS_C_API_REFLECT=1"
sources spirv*.cpp
shared libspirv-cross.so -lc++ -l:libm.so.1
