#pragma once
#define AL_API __attribute__((visibility("default")))
#define ALC_API AL_API
#define ALIGN(x) __attribute__((aligned(x)))
#define ASSUME_ALIGNED(x, y) __builtin_assume_aligned(x, y)
#define HAVE_ALIGNED_ALLOC
#define HAVE_SSE
#define HAVE_SSE2
#define HAVE_LRINTF
#define HAVE_MODFF
#define HAVE_LOG2F
#define HAVE_CBRTF
#define HAVE_COPYSIGNF
#define HAVE_STRTOF
#define HAVE_STRNLEN
#define SIZEOF_LONG __SIZEOF_LONG__
#define SIZEOF_LONG_LONG __SIZEOF_LONG_LONG__
#define HAVE_C99_BOOL
#define HAVE_C11_STATIC_ASSERT
#define HAVE_C11_ALIGNAS
#define HAVE_C11_ATOMIC
#define HAVE_GCC_DESTRUCTOR
#define HAVE_GCC_FORMAT
#define HAVE_STDINT_H
#define HAVE_STDBOOL_H
#define HAVE_STDALIGN_H
#define HAVE_STRINGS_H
#define HAVE_CPUID_H
#define HAVE_FLOAT_H
#define HAVE_FENV_H
#define HAVE_GCC_GET_CPUID
