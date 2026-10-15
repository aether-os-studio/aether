#include <sysdeps/generic/sysdep.h>

#ifdef __ASSEMBLER__
#include <sys/asm.h>
#define ENTRY(name) LEAF(name)
#define L(label) .L##label
#endif
