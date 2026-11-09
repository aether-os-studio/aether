#ifndef AETHER_CRYPTO_ASSERT_H
#define AETHER_CRYPTO_ASSERT_H
#include <aether/syscall.h>
#define assert(expression)                                                     \
    ((expression) ? (void)0                                                    \
                  : aether_log_panic(#expression, sizeof(#expression) - 1U))
#endif
