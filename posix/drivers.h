#ifndef POSIX_DRIVERS_H
#define POSIX_DRIVERS_H

#include <aether/archive.h>
#include <aether/boot.h>

void posix_drivers_init(const struct aether_bootstrap *boot,
                        const struct aether_archive *archive);
void posix_drivers_run(void);

#endif
