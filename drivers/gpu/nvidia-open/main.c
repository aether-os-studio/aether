#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <aether/boot.h>
#include <aether/exec.h>
#include <lcompat/gpu-pci.h>
#include <lcompat/nvidia-cdev.h>
#include <lcompat/nvidia-firmware-size.h>

int main(int argc, char **argv) {
    const struct aether_bootstrap *boot =
        (const void *)getauxval(AETHER_AT_BOOTSTRAP);
    if (argc != 2) {
        fprintf(stderr, "usage: nvidia-open PCI-device-path\n");
        return EXIT_FAILURE;
    }
    if (!boot || !boot->endpoint) {
        fprintf(stderr, "nvidia-open: %s: missing Aether bus endpoint\n",
                argv[1]);
        return EXIT_FAILURE;
    }
    const char *slot = strrchr(argv[1], '/');
    slot = slot ? slot + 1 : argv[1];
    fprintf(stderr, "nvidia-open: probing PCI %s\n", slot);
    int error = lcompat_gpu_run_with_memory(
        boot->endpoint, slot, "nvidia_drm.modeset=1 nvidia.NVreg_EnableMSI=0",
        NVIDIA_FIRMWARE_WORKING_SET, lcompat_nvidia_publish);
    if (error)
        fprintf(stderr, "nvidia-open: %s: %s\n", argv[1], strerror(-error));
    return error ? EXIT_FAILURE : EXIT_SUCCESS;
}
