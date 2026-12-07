#ifndef POSIX_WORK_H
#define POSIX_WORK_H

#include "state.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum posix_worker_slot {
    POSIX_WORK_ACCEPT_SLOT = POSIX_PROCESS_LIMIT,
    POSIX_WORK_SERVICE_SLOT,
    POSIX_WORK_DRIVER_SLOT,
    POSIX_WORK_DISPATCHER_SLOT
};

enum posix_work_kind {
    POSIX_WORK_FRESH,
    POSIX_WORK_FILE,
    POSIX_WORK_MESSAGE,
    POSIX_WORK_MOUNT,
    POSIX_WORK_VT,
    POSIX_WORK_ANSWER,
    POSIX_WORK_MONITOR,
    POSIX_WORK_PROBE,
    POSIX_WORK_SERVICES,
    POSIX_WORK_DRIVERS,
    POSIX_WORK_CONNECT,
    POSIX_WORK_SIGNAL,
    POSIX_WORK_CONTROL
};

struct posix_work {
    uintptr_t argument;
    uint32_t kind;
};

void posix_work_init(void (*run)(const struct posix_work *),
                     void (*done)(size_t));
bool posix_work_prepare(size_t slot);
bool posix_work_try_post(size_t slot, uintptr_t argument, uint32_t kind);
void posix_work_retire(size_t slot);
/* The dispatcher uses the slot after the worker array. No native TLS required.
 */
size_t posix_work_current_slot(void);

#endif
