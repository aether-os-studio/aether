#ifndef BUSYBOX_DRIVER_LOAD_H
#define BUSYBOX_DRIVER_LOAD_H

#include "command.h"

bool driver_index(const char *text, uint64_t *value);
int driver_load(int argc, const char *const *argv, struct bytes *password);
int driver_password(bool stdin_password, struct bytes *password);

#endif
