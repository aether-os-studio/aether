#ifndef LCOMPAT_FIRMWARE_H
#define LCOMPAT_FIRMWARE_H

struct aether_bootstrap;
/* Populate the private Linux root from the boot archive before USB attach. */
int lcompat_stage_firmware(const struct aether_bootstrap *boot,
                           const char *manifest);

#endif
