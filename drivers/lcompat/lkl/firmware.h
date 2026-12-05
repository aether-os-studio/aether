#ifndef LCOMPAT_FIRMWARE_H
#define LCOMPAT_FIRMWARE_H

/* Copy a port's firmware from the host rootfs into its private Linux root
 * before attaching hardware. Returns zero or a negative errno. */
int lcompat_stage_firmware(const char *directory, const char *manifest);

#endif
