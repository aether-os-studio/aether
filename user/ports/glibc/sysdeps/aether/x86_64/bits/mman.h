#ifndef _SYS_MMAN_H
#error "Never use <bits/mman.h> directly; include <sys/mman.h> instead."
#endif

#define MAP_32BIT 0x40
#define MAP_ABOVE4G 0x80
#ifdef __USE_MISC
#define SHADOW_STACK_SET_TOKEN 0x1
#endif

#include <bits/mman-map-flags-generic.h>
#include <bits/mman-linux.h>
