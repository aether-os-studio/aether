#include "driver-load.h"

int command(int argc, const char *const *argv) {
    return driver_load(argc - 1, argv + 1, NULL);
}
