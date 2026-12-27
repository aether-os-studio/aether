#pragma once
#include <stdint.h>
/* Callee-saved register image, stack pointer and return PC. */
#if defined(__x86_64__)
typedef uint64_t jmp_buf[8];
#elif defined(__aarch64__)
typedef uint64_t jmp_buf[21];
#elif defined(__riscv)
typedef struct {
    uintptr_t general[14];
    uint64_t floating[12];
} jmp_buf[1];
#endif
int setjmp(jmp_buf) __attribute__((returns_twice));
_Noreturn void longjmp(jmp_buf, int);
#define _setjmp setjmp
#define _longjmp longjmp
