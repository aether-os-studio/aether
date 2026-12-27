# The Aether Operating System

Aether is a microkernel operating system, 
which uses shared memory IPC communication almost universally.

## What is this about?

This is the main repository of Aether, a microkernel-based operating system.

## What is different from other operating system kernels?

Aether is based on a microkernel architecture, 
which makes its kernel less prone to deadlocks and crashes, greatly improving stability and security

## Userland

Aether boots native programs and drivers from `initramfs.cpio`. Init starts
services from `user/images/boot.conf` and they discover one another through
ambus. The Realtek, Intel Wi-Fi, and NVIDIA driver packages use LKL for their
kernel modules. The userland image has no distribution packages or shell.

## Configuring the build

Kconfig selects the drivers and services built into the images.
`make menuconfig` writes `.config` (`make defconfig`, `make olddefconfig`,
`make savedefconfig` and `make showconfig` are also available, and
`CONFIG=path/to/file` selects another file).
