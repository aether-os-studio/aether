/* What a 32-bit core cannot do itself: 64-bit division, which clang calls
 * rather than emitting. The eight-byte atomics live in `atomics.c`. */
#include <stdint.h>

/* Restoring division, scaled so the loop runs once per significant bit. */
unsigned long long __udivdi3(unsigned long long numerator,
                             unsigned long long denominator) {
    if (denominator == 0)
        return 0;
    unsigned int shift = 0;
    while ((denominator & (UINT64_C(1) << 63)) == 0 &&
           denominator <= (numerator >> 1)) {
        denominator <<= 1;
        ++shift;
    }

    unsigned long long quotient = 0;
    for (;;) {
        if (numerator >= denominator) {
            numerator -= denominator;
            quotient |= UINT64_C(1) << shift;
        }
        if (shift == 0)
            break;
        denominator >>= 1;
        --shift;
    }
    return quotient;
}

unsigned long long __umoddi3(unsigned long long numerator,
                             unsigned long long denominator) {
    return numerator - __udivdi3(numerator, denominator) * denominator;
}

long long __divdi3(long long numerator, long long denominator) {
    unsigned long long left = (unsigned long long)numerator;
    unsigned long long right = (unsigned long long)denominator;
    int negative = (int)((numerator < 0) != (denominator < 0));
    if (numerator < 0)
        left = 0ULL - left;
    if (denominator < 0)
        right = 0ULL - right;
    unsigned long long quotient = __udivdi3(left, right);
    return (long long)(negative ? 0ULL - quotient : quotient);
}

long long __moddi3(long long numerator, long long denominator) {
    unsigned long long left = (unsigned long long)numerator;
    unsigned long long right = (unsigned long long)denominator;
    int negative = (int)(numerator < 0);
    if (numerator < 0)
        left = 0ULL - left;
    if (denominator < 0)
        right = 0ULL - right;
    unsigned long long remainder = __umoddi3(left, right);
    return negative != 0 ? -(long long)remainder : (long long)remainder;
}

/* RV32D converts each 32-bit half exactly. Only the final addition rounds.
 * A signed high half also handles negative values, including INT64_MIN. */
double __floatdidf(int64_t value) {
    int32_t high = (int32_t)((uint64_t)value >> 32);
    return (double)high * 0x1p32 + (double)(uint32_t)value;
}

double __floatundidf(uint64_t value) {
    return (double)(uint32_t)(value >> 32) * 0x1p32 + (double)(uint32_t)value;
}
