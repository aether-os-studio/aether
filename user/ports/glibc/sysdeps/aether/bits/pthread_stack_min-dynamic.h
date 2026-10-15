/* The possibly-dynamic form of PTHREAD_STACK_MIN.

   `__USE_DYNAMIC_STACK_SIZE` asks for a stack minimum that a running system
   may report and change -- it exists for systems where the kernel's own
   minimum depends on what is configured. Aether's minimum is a constant the
   library chose (see <bits/pthread_stack_min.h>) and nothing about the
   machine moves it, so this file is the *fallback* rather than a second
   answer: whatever the macro was defined as is what it stays. */

#ifndef PTHREAD_STACK_MIN
#include <bits/pthread_stack_min.h>
#endif
