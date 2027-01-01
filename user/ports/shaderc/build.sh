license LICENSE
licenses="$out/share/licenses/$package"
cp "$GLSLANG/LICENSE.txt" "$licenses/glslang.txt"
cp "$SPIRV_HEADERS/LICENSE" "$licenses/spirv-headers.txt"
cp "$SPIRV_TOOLS/LICENSE" "$licenses/spirv-tools.txt"
mkdir -p generated/glslang glslang
cp -R "$GLSLANG/." glslang/
patch -s -d glslang -p1 < "$recipe/native.patch"

grammar=$SPIRV_HEADERS/include/spirv/unified1
tools=$SPIRV_TOOLS/utils
set --
for spec in ,glsl.std.450 ,opencl.std.100 CLDEBUG100_,opencl.debuginfo.100 \
        SHDEBUG100_,nonsemantic.shader.debuginfo.100 ,spv-amd-shader-explicit-vertex-parameter \
        ,spv-amd-shader-trinary-minmax ,spv-amd-gcn-shader ,spv-amd-shader-ballot \
        ,debuginfo ,nonsemantic.clspvreflection ,nonsemantic.vkspreflection \
        TOSA_,tosa.001000.1 ,arm.motion-engine.100; do
    set -- "$@" "--extinst=${spec%,*},$grammar/extinst.${spec#*,}.grammar.json"
done
python3 "$tools/ggt.py" --core-tables-body-output=generated/core_tables_body.inc \
    --core-tables-header-output=generated/core_tables_header.inc \
    --spirv-core-grammar="$grammar/spirv.core.grammar.json" "$@"
for spec in DebugInfo,debuginfo OpenCLDebugInfo100,opencl.debuginfo.100 \
        NonSemanticShaderDebugInfo100,nonsemantic.shader.debuginfo.100; do
    python3 "$tools/generate_language_headers.py" \
        --extinst-grammar="$grammar/extinst.${spec#*,}.grammar.json" \
        --extinst-output-path="generated/${spec%,*}.h"
done
python3 "$tools/generate_registry_tables.py" --xml="$SPIRV_HEADERS/include/spirv/spir-v.xml" \
    --generator-output=generated/generators.inc
python3 "$tools/update_build_version.py" "$SPIRV_TOOLS/CHANGES" generated/build-version.inc
python3 glslang/build_info.py glslang -i glslang/build_info.h.tmpl -o generated/glslang/build_info.h
python3 glslang/gen_extension_headers.py -i glslang/glslang/ExtensionHeaders \
    -o generated/glslang/glsl_intrinsic_header.h

flags="-fvisibility=hidden -DSHADERC_SHAREDLIB -DSHADERC_IMPLEMENTATION
    -DSPIRV_TOOLS_SHAREDLIB -DSPIRV_TOOLS_IMPLEMENTATION
    -DGLSLANG_IS_SHARED_LIBRARY=1 -DGLSLANG_EXPORTING -DENABLE_HLSL -DENABLE_SPIRV
    -DENABLE_OPT=1 -Igenerated -I$src/libshaderc/include -I$src/libshaderc_util/include
    -Iglslang -I$SPIRV_TOOLS -I$SPIRV_TOOLS/include -I$SPIRV_HEADERS/include"
sources "$src/libshaderc/src/shaderc.cc"
for unit in "$src/libshaderc_util/src/"*.cc; do
    case "$unit" in *_test.cc) continue;; esac
    sources "$unit"
done
for dir in GenericCodeGen MachineIndependent MachineIndependent/preprocessor \
        HLSL ResourceLimits CInterface OSDependent/Unix; do
    sources glslang/glslang/"$dir/"*.cpp
done
sources glslang/SPIRV/*.cpp
for dir in . util val opt; do
    for unit in "$SPIRV_TOOLS/source/$dir/"*.cpp; do
        case "$unit" in */mimalloc.cpp) continue;; esac
        sources "$unit"
    done
done
shared libshaderc.so -lc++ -l:libm.so.1
