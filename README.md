# The Aether Operating System

Aether is a microkernel operating system, 
which uses shared memory IPC communication almost universally.

![Screenshot](assets/screenshots/aether-umbriel-es2gears.png)

## What is this about?

This is the main repository of Aether, a microkernel-based operating system.

## What is different from other operating system kernels?

Aether is based on a microkernel architecture, 
which makes its kernel less prone to deadlocks and crashes, greatly improving stability and security

## Supported Software

Programs supported on Aether include [noctalia](https://github.com/noctalia-dev/noctalia), [umbriel](https://github.com/noctalia-dev/umbriel), GNU Coreutils, Bash and others

## Configuring the build

Which drivers are built and put into the initramfs is chosen with Kconfig:
`make menuconfig` writes `.config` (`make defconfig`, `make olddefconfig`,
`make savedefconfig` and `make showconfig` work as on Linux, and
`CONFIG=path/to/file` selects another file).
