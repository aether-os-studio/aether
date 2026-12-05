/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LKL_NVIDIA_INIT_H
#define _LKL_NVIDIA_INIT_H
#include <linux/module.h>
#include <asm/gpu-file.h>

int __init lkl_nvidia_load(const char *module, int (*initialize)(void));

/* Built-in initcalls continue after errors. External NVIDIA modules expect
 * modprobe to invoke each initializer only after its providers succeeded.
 * The DRM core itself is a device_initcall. */
#undef module_init
#define module_init(fn)                                                        \
    static int __init lkl_init_##fn(void) {                                    \
        return lkl_nvidia_load(KBUILD_MODNAME, fn);                            \
    }                                                                          \
    late_initcall(lkl_init_##fn)
#endif
