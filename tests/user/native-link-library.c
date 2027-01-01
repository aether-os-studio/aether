#include <aether/syscall.h>

int native_link_dependency(void);
void native_link_finalized(void);

static int value;

__attribute__((constructor)) static void init(void) {
    if (aether_clock(AETHER_CLOCK_MONOTONIC) >= 0)
        value = native_link_dependency() + 1;
}

__attribute__((destructor)) static void fini(void) { native_link_finalized(); }

int native_link_value(void) { return value; }
