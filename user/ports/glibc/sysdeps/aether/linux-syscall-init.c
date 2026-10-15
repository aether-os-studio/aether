/* Targets without an instruction gateway still use the common syscall
   translation through libc. Architecture sysdeps override this initializer
   when their exception entry supports direct Linux instructions. */
#include "aether-linux-syscall.h"

int __aether_linux_gateway_init(void) { return 0; }
