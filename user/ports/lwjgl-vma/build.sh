license LICENSE.md modules/lwjgl/vma/vma_license.txt
modules=$src/modules/lwjgl
jdk=$lib/jdk/include
flags="-fvisibility=hidden -I$modules/core/src/main/c -I$modules/vma/src/main/c
    -I$jdk -I$jdk/aether -include stdarg.h -include stdint.h
    -DDISABLE_WARNINGS()= -DENABLE_WARNINGS()="
sources "$modules/vma/src/generated/c/"*.cpp
shared liblwjgl_vma.so -lc++ -l:libm.so.1
