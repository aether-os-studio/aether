#ifndef ARCH_SBI_H
#define ARCH_SBI_H

#include <kernel/base.h>

/* Extension identifiers, spelled as the four characters they encode. */
#define SBI_TIME UINT32_C(0x54494d45)
#define SBI_IPI UINT32_C(0x735049)
#define SBI_RFENCE UINT32_C(0x52464e43)
#define SBI_HSM UINT32_C(0x48534d)
#define SBI_SRST UINT32_C(0x53525354)

struct sbi_result {
    int32_t error;
    uint32_t value;
};

static inline struct sbi_result sbi_call5(uint32_t extension, uint32_t function,
                                          uint32_t first, uint32_t second,
                                          uint32_t third, uint32_t fourth,
                                          uint32_t fifth) {
    register uint32_t a0 __asm__("a0") = first;
    register uint32_t a1 __asm__("a1") = second;
    register uint32_t a2 __asm__("a2") = third;
    register uint32_t a3 __asm__("a3") = fourth;
    register uint32_t a4 __asm__("a4") = fifth;
    register uint32_t a6 __asm__("a6") = function;
    register uint32_t a7 __asm__("a7") = extension;

    __asm__ volatile("ecall"
                     : "+r"(a0), "+r"(a1)
                     : "r"(a2), "r"(a3), "r"(a4), "r"(a6), "r"(a7)
                     : "memory");
    return (struct sbi_result){(int32_t)a0, a1};
}

/* A call with its last argument unused, and the probe that asks whether an
 * extension exists at all. */
static inline struct sbi_result sbi_call(uint32_t extension, uint32_t function,
                                         uint32_t first, uint32_t second,
                                         uint32_t third, uint32_t fourth) {
    return sbi_call5(extension, function, first, second, third, fourth, 0);
}

static inline bool sbi_extension(uint32_t extension) {
    struct sbi_result result = sbi_call(0x10, 3, extension, 0, 0, 0);
    return result.error == 0 && result.value != 0;
}

#endif
