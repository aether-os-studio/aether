# The host compiler is also used by tests to generate SPIR-V inputs.
license LICENSE.txt
[ "$AETHER_ARCH" = x86_64 ] || return 0
mkdir -p "$out/libexec" glslang
if command -v glslangValidator >/dev/null; then
    cp -L "$(command -v glslangValidator)" "$out/libexec/glslang"
    return 0
fi
python3 "$src/build_info.py" "$src" -i "$src/build_info.h.tmpl" -o glslang/build_info.h
python3 "$src/gen_extension_headers.py" -i "$src/glslang/ExtensionHeaders" -o glslang/glsl_intrinsic_header.h
for file in "$src"/glslang/GenericCodeGen/*.cpp "$src"/glslang/MachineIndependent/*.cpp \
            "$src"/glslang/MachineIndependent/preprocessor/*.cpp "$src"/glslang/OSDependent/Unix/ossource.cpp \
            "$src"/glslang/ResourceLimits/ResourceLimits.cpp "$src"/SPIRV/*.cpp "$src"/StandAlone/StandAlone.cpp; do
    obj=${file##*/}.o
    pool_add "${CXX:-c++}" -std=c++17 -O1 -DNDEBUG -DENABLE_SPIRV -DENABLE_OPT=0 -I. -I"$src" -c "$file" -o "$obj"
    objects="$objects $obj"
done
pool_drain
"${CXX:-c++}" -pthread $objects -o "$out/libexec/glslang"
