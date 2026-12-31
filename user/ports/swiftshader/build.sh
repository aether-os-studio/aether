license LICENSE.txt
# Subzero has no code generator for the AArch64 and RISC-V ABIs.
[ "$AETHER_ARCH" = x86_64 ] || return 0
third=$src/third_party
tools=$third/SPIRV-Tools
headers=$third/SPIRV-Headers/include
grammar=$headers/spirv/unified1
mkdir -p generated/llvm/Config generated/machine upstream/src/Reactor upstream/third_party/marl/src
cp -R "$src/src/WSI" upstream/src/
patch -s -d upstream/src/WSI -p1 <"$recipe/wsi.patch"
cp "$src/src/Reactor/ExecutableMemory.cpp" upstream/src/Reactor/
cp "$third/marl/src/thread.cpp" "$third/marl/src/memory.cpp" upstream/third_party/marl/src/
patch -s -d upstream -p1 <"$recipe/native.patch"
for file in "$third/"*/LICENSE*; do
    [ -f "$file" ] || continue
    dir=$(basename "$(dirname "$file")")
    cp "$file" "$out/share/licenses/$package/$dir-${file##*/}"
done
echo '#include <endian.h>' >generated/machine/endian.h
echo '#include <string.h>' >generated/memory.h
llvm=$third/llvm-subzero
sed -E '/^#include <features.h>/d;
        /^#define HAVE_(DLFCN_H|DLOPEN|DLERROR|DLSYM|DLADDR|DLCLOSE|LINK_H|LSEEK64|SYS_WAIT_H|SYS_UIO_H|SYS_IOCTL_H|UTIME_H|SYS_MOUNT_H|SYS_STATVFS_H|SYS_STATFS_H|SYS_SYSCTL_H|SYS_SOCKET_H|UNWIND_H|EXECINFO_H|SPAWN_H|POSIX_SPAWN|BACKTRACE|LIBEDIT|SYS_PARAM_H|MALLOC_H|MALLINFO|SBRK|GETPAGESIZE|GETRLIMIT|SETRLIMIT) /d' \
    "$llvm/build/Linux/include/llvm/Config/config.h" >generated/llvm/Config/config.h

python3 "$tools/utils/update_build_version.py" "$tools/CHANGES" generated/build-version.inc
python3 "$tools/utils/generate_registry_tables.py" --xml="$headers/spirv/spir-v.xml" --generator-output=generated/generators.inc
python3 "$tools/utils/ggt.py" --core-tables-body-output=generated/core_tables_body.inc \
    --core-tables-header-output=generated/core_tables_header.inc \
    --spirv-core-grammar="$grammar/spirv.core.grammar.json" \
    --extinst=,"$grammar/extinst.glsl.std.450.grammar.json" \
    --extinst=,"$grammar/extinst.opencl.std.100.grammar.json" \
    --extinst=CLDEBUG100_,"$grammar/extinst.opencl.debuginfo.100.grammar.json" \
    --extinst=SHDEBUG100_,"$grammar/extinst.nonsemantic.shader.debuginfo.100.grammar.json" \
    --extinst=,"$grammar/extinst.spv-amd-shader-explicit-vertex-parameter.grammar.json" \
    --extinst=,"$grammar/extinst.spv-amd-shader-trinary-minmax.grammar.json" \
    --extinst=,"$grammar/extinst.spv-amd-gcn-shader.grammar.json" \
    --extinst=,"$grammar/extinst.spv-amd-shader-ballot.grammar.json" \
    --extinst=,"$grammar/extinst.debuginfo.grammar.json" \
    --extinst=,"$grammar/extinst.nonsemantic.clspvreflection.grammar.json" \
    --extinst=TOSA_,"$grammar/extinst.tosa.001000.1.grammar.json"
for spec in debuginfo:DebugInfo nonsemantic.shader.debuginfo.100:NonSemanticShaderDebugInfo100 opencl.debuginfo.100:OpenCLDebugInfo100; do
    python3 "$tools/utils/generate_language_headers.py" \
        --extinst-grammar="$grammar/extinst.${spec%:*}.grammar.json" --extinst-output-path="generated/${spec#*:}.h"
done

base="-Igenerated -D_SC_PAGE_SIZE=_SC_PAGESIZE -DSWIFTSHADER_LOGGING_LEVEL=Info -DNDEBUG"
flags="$base -std=c++20 -fno-rtti -I$third/marl/include -I$third/marl/src -fvisibility=hidden"
sources upstream/third_party/marl/src/*.cpp "$third/marl/src/"debug.cpp \
        "$third/marl/src/"scheduler.cpp "$third/marl/src/"trace.cpp
flags="$base -I$third/marl/include -I$third/marl/src"
sources "$third/marl/src/osfiber_x64.c" "$third/marl/src/osfiber_asm_x64.S"
flags="$base -I$llvm/include -I$llvm/build/Linux/include"
sources "$llvm/lib/Support/"*.c
flags="$flags -fno-rtti -Wno-deprecated-declarations"
sources "$recipe/files.cpp" "$llvm/lib/Demangle/"*.cpp
for unit in "$llvm/lib/Support/"*.cpp; do
    case "${unit##*/}" in Program.cpp|Path.cpp|Signals.cpp) continue;; esac
    sources "$unit"
done

subzero=$third/subzero
flags="$flags -I$subzero -I$subzero/pnacl-llvm/include -DALLOW_DUMP=0 -DALLOW_LLVM_CL=0
       -DALLOW_LLVM_IR=0 -DALLOW_LLVM_IR_AS_INPUT=0 -DALLOW_MINIMAL_BUILD=0
       -DALLOW_TIMERS=0 -DALLOW_WASM=0 -DICE_THREAD_LOCAL_HACK=0 -DSZTARGET=X8664"
for unit in $(sed -n '/^set(SUBZERO_SRC_FILES/,/^)/p' "$subzero/CMakeLists.txt" |
              sed -n 's/^ *\(src\/.*\.cpp\)$/\1/p'); do
    sources "$subzero/$unit"
done
sources "$subzero/src/"*X8664.cpp
flags="$flags -I$src/src/Reactor -I$third/marl/include"
sources upstream/src/Reactor/ExecutableMemory.cpp
for unit in $(sed '/^set(LLVM_SRC_FILES/,$d' "$src/src/Reactor/CMakeLists.txt" |
              sed -n 's/^ *\([a-zA-Z0-9_]*\.cpp\)$/\1/p'); do
    [ "$unit" = ExecutableMemory.cpp ] || sources "$src/src/Reactor/$unit"
done

flags="$base -I$headers -I$tools -I$tools/include -ftemplate-depth=1024 -fno-rtti"
for unit in "$tools/source/"*.cpp "$tools/source/util/"*.cpp \
            "$tools/source/val/"*.cpp "$tools/source/opt/"*.cpp; do
    case "${unit##*/}" in pch_*.cpp|mimalloc.cpp) continue;; esac
    sources "$unit"
done

astc=$third/astc-encoder/Source
flags="$base -Iupstream/src -I$src/src -I$src/include -I$third/marl/include -I$tools/include
    -I$headers -I$src/src/Reactor -I$src/src/Pipeline -I$astc -fno-rtti
    -DVK_USE_PLATFORM_WAYLAND_KHR -DVK_USE_PLATFORM_XCB_KHR -DSWIFTSHADER_ENABLE_ASTC -DVULKAN_HPP_ENABLE_DYNAMIC_LOADER_TOOL=0 -DVK_EXPORT="
sources "$astc/"*.cpp "$src/src/Device/"*.cpp "$src/src/Pipeline/"*.cpp \
    upstream/src/WSI/HeadlessSurfaceKHR.cpp upstream/src/WSI/VkSurfaceKHR.cpp \
    upstream/src/WSI/VkSwapchainKHR.cpp upstream/src/WSI/XcbSurfaceKHR.cpp "$recipe/wayland.cpp"
for unit in "$src/src/System/"*.cpp "$src/src/Vulkan/"*.cpp; do
    case "${unit##*/}" in Socket.cpp|VkDeviceMemoryExternalAndroid.cpp) continue;; esac
    sources "$unit"
done
echo '{ global: sw_icd*; local: *; };' > exports
shared libvulkan_swiftshader.so --version-script=exports -Bsymbolic-functions \
    --defsym=sw_icdGetInstanceProcAddr=vk_icdGetInstanceProcAddr \
    --defsym=sw_icdGetPhysicalDeviceProcAddr=vk_icdGetPhysicalDeviceProcAddr \
    --defsym=sw_icdNegotiateLoaderICDInterfaceVersion=vk_icdNegotiateLoaderICDInterfaceVersion \
    -l:libwayland-client.so.0 -l:libxcb.so.1 -lc++ -l:libm.so.1
