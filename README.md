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

To use pacman, please init the keyring using `pacman-key --init` and `pacman-key --populate archlinux`

Use `pacman -Q` to list installed packages and `sudo pacman -Sy` to synchronize
the repositories before the first install.
Update Aether's native packages with the OS image.

## Configuring the build

Kconfig selects the drivers and services built into the images.
`make menuconfig` writes `.config` (`make defconfig`, `make olddefconfig`,
`make savedefconfig` and `make showconfig` work as on Linux, and
`CONFIG=path/to/file` selects another file).

After the root filesystem takes over, the POSIX driver worker reads
`/etc/drivers.d/*.conf` in filename order. Each line contains a PCI or USB
modalias pattern, an absolute path to a native ELF, and an optional `admin`
flag for drivers that register privileged bus services. Patterns accept
`*` and `?`. A `#` starts a comment. The first matching rule starts one
driver for the device, passing the PCI slot or USB endpoint as `argv[1]`.
The driver owns its shutdown when the device disappears. PCI matching uses
the kernel's boot-time device catalog. USB matching also handles devices
plugged in after boot.
