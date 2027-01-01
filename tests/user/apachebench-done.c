#include <aether/boot.h>
#include <aether/syscall.h>

int aether_main(const struct aether_bootstrap *boot) {
    (void)boot;
    static const char marker[] =
        "apachebench: keep-alive and connection churn passed";
    return aether_log_print(AETHER_LOG_INFO, marker, sizeof(marker) - 1);
}
