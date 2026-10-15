#ifndef AETHER_LWIP_CC_H
#define AETHER_LWIP_CC_H

#include <aether/string.h>
#include <aether/umalloc.h>
#include <stdint.h>
#include <stddef.h>

#define LWIP_NO_INTTYPES_H 1
#define LWIP_NO_CTYPE_H 1
#define BYTE_ORDER LITTLE_ENDIAN
#define U16_F "u"
#define S16_F "d"
#define X16_F "x"
#define U32_F "u"
#define S32_F "d"
#define X32_F "x"
#define SZT_F "zu"
#define LWIP_PLATFORM_DIAG(message) ((void)0)
void aether_lwip_assert(const char *message, const char *file, unsigned line);
#define LWIP_PLATFORM_ASSERT(message)                                          \
    aether_lwip_assert(message, __FILE__, __LINE__)
uint32_t aether_lwip_random(void);
#define LWIP_RAND() aether_lwip_random()
#define MEM_CUSTOM_MALLOC umalloc
#define MEM_CUSTOM_FREE ufree
#define MEM_CUSTOM_CALLOC ucalloc

#endif
