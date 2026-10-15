#include <signal.h>
#include "aether-libc.h"
#include "aether-posix.h"
#include "signal-session.h"

int sigaltstack(const stack_t *stack, stack_t *previous) {
    return __aether_finish(__aether_signal_altstack(stack, previous));
}
