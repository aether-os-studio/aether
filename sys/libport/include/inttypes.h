#pragma once
#include <stdint.h>
#include <stdlib.h>

/* Native 64-bit targets use LP64. */
#if __SIZEOF_LONG__ == 8
#define PORT_INT64_PREFIX "l"
#else
#define PORT_INT64_PREFIX "ll"
#endif
#if __SIZEOF_POINTER__ == 8
#define PORT_INTPTR_PREFIX PORT_INT64_PREFIX
#else
#define PORT_INTPTR_PREFIX ""
#endif
#define PRId8                                                                  \
    "hh"                                                                       \
    "d"
#define PRIi8                                                                  \
    "hh"                                                                       \
    "i"
#define PRIo8                                                                  \
    "hh"                                                                       \
    "o"
#define PRIu8                                                                  \
    "hh"                                                                       \
    "u"
#define PRIx8                                                                  \
    "hh"                                                                       \
    "x"
#define PRIX8                                                                  \
    "hh"                                                                       \
    "X"
#define PRId16                                                                 \
    "h"                                                                        \
    "d"
#define PRIi16                                                                 \
    "h"                                                                        \
    "i"
#define PRIo16                                                                 \
    "h"                                                                        \
    "o"
#define PRIu16                                                                 \
    "h"                                                                        \
    "u"
#define PRIx16                                                                 \
    "h"                                                                        \
    "x"
#define PRIX16                                                                 \
    "h"                                                                        \
    "X"
#define PRId32                                                                 \
    ""                                                                         \
    "d"
#define PRIi32                                                                 \
    ""                                                                         \
    "i"
#define PRIo32                                                                 \
    ""                                                                         \
    "o"
#define PRIu32                                                                 \
    ""                                                                         \
    "u"
#define PRIx32                                                                 \
    ""                                                                         \
    "x"
#define PRIX32                                                                 \
    ""                                                                         \
    "X"
#define PRId64 PORT_INT64_PREFIX "d"
#define PRIi64 PORT_INT64_PREFIX "i"
#define PRIo64 PORT_INT64_PREFIX "o"
#define PRIu64 PORT_INT64_PREFIX "u"
#define PRIx64 PORT_INT64_PREFIX "x"
#define PRIX64 PORT_INT64_PREFIX "X"
#define PRIdMAX PORT_INT64_PREFIX "d"
#define PRIiMAX PORT_INT64_PREFIX "i"
#define PRIoMAX PORT_INT64_PREFIX "o"
#define PRIuMAX PORT_INT64_PREFIX "u"
#define PRIxMAX PORT_INT64_PREFIX "x"
#define PRIXMAX PORT_INT64_PREFIX "X"
#define PRIdPTR PORT_INTPTR_PREFIX "d"
#define PRIiPTR PORT_INTPTR_PREFIX "i"
#define PRIoPTR PORT_INTPTR_PREFIX "o"
#define PRIuPTR PORT_INTPTR_PREFIX "u"
#define PRIxPTR PORT_INTPTR_PREFIX "x"
#define PRIXPTR PORT_INTPTR_PREFIX "X"
#define SCNd8                                                                  \
    "hh"                                                                       \
    "d"
#define SCNi8                                                                  \
    "hh"                                                                       \
    "i"
#define SCNo8                                                                  \
    "hh"                                                                       \
    "o"
#define SCNu8                                                                  \
    "hh"                                                                       \
    "u"
#define SCNx8                                                                  \
    "hh"                                                                       \
    "x"
#define SCNd16                                                                 \
    "h"                                                                        \
    "d"
#define SCNi16                                                                 \
    "h"                                                                        \
    "i"
#define SCNo16                                                                 \
    "h"                                                                        \
    "o"
#define SCNu16                                                                 \
    "h"                                                                        \
    "u"
#define SCNx16                                                                 \
    "h"                                                                        \
    "x"
#define SCNd32                                                                 \
    ""                                                                         \
    "d"
#define SCNi32                                                                 \
    ""                                                                         \
    "i"
#define SCNo32                                                                 \
    ""                                                                         \
    "o"
#define SCNu32                                                                 \
    ""                                                                         \
    "u"
#define SCNx32                                                                 \
    ""                                                                         \
    "x"
#define SCNd64 PORT_INT64_PREFIX "d"
#define SCNi64 PORT_INT64_PREFIX "i"
#define SCNo64 PORT_INT64_PREFIX "o"
#define SCNu64 PORT_INT64_PREFIX "u"
#define SCNx64 PORT_INT64_PREFIX "x"
#define SCNdMAX PORT_INT64_PREFIX "d"
#define SCNiMAX PORT_INT64_PREFIX "i"
#define SCNoMAX PORT_INT64_PREFIX "o"
#define SCNuMAX PORT_INT64_PREFIX "u"
#define SCNxMAX PORT_INT64_PREFIX "x"
#define SCNdPTR PORT_INTPTR_PREFIX "d"
#define SCNiPTR PORT_INTPTR_PREFIX "i"
#define SCNoPTR PORT_INTPTR_PREFIX "o"
#define SCNuPTR PORT_INTPTR_PREFIX "u"
#define SCNxPTR PORT_INTPTR_PREFIX "x"

static inline intmax_t imaxabs(intmax_t x) { return x < 0 ? -x : x; }
