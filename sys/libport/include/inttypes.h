#pragma once
#include <stdint.h>
#include <stdlib.h>
#define PRIdMAX __INTMAX_FMTd__
#define PRIuMAX __UINTMAX_FMTu__
#define PRIxMAX __UINTMAX_FMTx__
#define PRIoMAX __UINTMAX_FMTo__
#define PRId64 __INT64_FMTd__
#define PRIu64 __UINT64_FMTu__
#define PRIx64 __UINT64_FMTx__
#define PRId32 "d"
#define PRIu32 "u"
#define PRIx32 "x"
#define PRIdPTR __INTPTR_FMTd__
#define PRIuPTR __UINTPTR_FMTu__
#define PRIxPTR __UINTPTR_FMTx__
#define PRIX32 "X"
#define PRIX64 __UINT64_FMTX__
#define PRId16 "d"
#define PRIu16 "u"
#define PRIx16 "x"
#define PRIX16 "X"
#define PRId8 "d"
#define PRIu8 "u"
#define PRIx8 "x"
#define PRIX8 "X"
#define PRIi32 "i"
#define PRIi64 __INT64_FMTi__
static inline intmax_t imaxabs(intmax_t x) { return x < 0 ? -x : x; }
#define SCNdPTR __INTPTR_FMTd__
#define SCNuPTR __UINTPTR_FMTu__
#define SCNxPTR __UINTPTR_FMTx__
#define PRIiMAX __INTMAX_FMTi__
#define PRIXMAX __UINTMAX_FMTX__
#define SCNiMAX __INTMAX_FMTi__
#define SCNuMAX __UINTMAX_FMTu__
#define SCNxMAX __UINTMAX_FMTx__
