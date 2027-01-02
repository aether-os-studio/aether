#include "port.h"
#include <sys/prctl.h>

int prctl(int option, ...) {
    if (option == PR_SET_PDEATHSIG)
        return 0;
    return port_error(ENOTSUP);
}
