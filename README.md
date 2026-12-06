# The Aether Operating System

Aether is a microkernel operating system, 
which uses shared memory IPC communication almost universally.

## What is this about?

This is the main repository of Aether, a microkernel-based operating system.

## What is different from other operating system kernels?

Aether is based on a microkernel architecture, 
which makes its kernel less prone to deadlocks and crashes, greatly improving stability and security

## Supported Software

The x86-64 root filesystem includes pacman. It boots to the console by default.
Enable `CONFIG_PLASMA` to install KDE Plasma for Wayland, Dolphin, and Konsole
and start Plasma Login Manager at boot.

Sign in as `void` with the initial password `void`. The account belongs to
`wheel` and can run `sudo` using its own password. Change the initial password
before exposing the system to other users.

The image registers installed packages with pacman, including Aether's libc.
The first boot generates the local pacman key and imports the Arch signing keys.
If initialization is still running when you first use pacman,
`sudo systemctl start aether-pacman-keyring.service` waits for it to finish.

Use `pacman -Q` to list installed packages and `sudo pacman -Sy` to synchronize
the repositories before the first install.
Update Aether's native packages with the OS image.

## Configuring the build

Which drivers are built and put into the initramfs is chosen with Kconfig:
`make menuconfig` writes `.config` (`make defconfig`, `make olddefconfig`,
`make savedefconfig` and `make showconfig` work as on Linux, and
`CONFIG=path/to/file` selects another file).
