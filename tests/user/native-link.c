#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/library.h>
#include <aether/syscall.h>
#include <stdbool.h>

static unsigned finalizers;

void native_link_finalized(void) { ++finalizers; }

int aether_main(const struct aether_bootstrap *boot) {
    if (aether_startup_symbol("aether_clock") != (void *)aether_clock ||
        aether_startup_symbol("native_link_finalized") !=
            (void *)native_link_finalized ||
        aether_startup_symbol("absent_native_link_symbol") != NULL)
        return AETHER_FAULT;

    for (unsigned run = 0; run < 2; ++run) {
        struct aether_library *library;
        int status = aether_tree_library_open(
            boot->endpoint, "fs/root", "/lib/liblink-guest.so.1", &library);
        if (status)
            return status;
        int (*value)(void) =
            (int (*)(void))aether_library_find(library, "native_link_value");
        bool passed =
            value && value() == 26 &&
            aether_library_find(library, "absent_native_link_symbol") == NULL;
        status = aether_library_close(library);
        if (status || !passed || finalizers != run + 1)
            return AETHER_FAULT;
    }

    const char success[] = "native loader: startup symbols, dependency "
                           "constructors and unload passed";
    return aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
}
