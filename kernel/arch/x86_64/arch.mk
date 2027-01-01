ifeq ($(TOOLCHAIN),llvm)
CC := clang
LD := ld.lld
OBJCOPY := llvm-objcopy
AR := llvm-ar
ARCH_CFLAGS := --target=x86_64-none-elf
else ifeq ($(TOOLCHAIN),gcc)
CC := gcc
LD := ld
OBJCOPY := objcopy
AR := ar
else
$(error Unsupported TOOLCHAIN '$(TOOLCHAIN)', use llvm or gcc)
endif
ARCH_CFLAGS += -mno-red-zone -mno-sse -mno-mmx -msoft-float -mcmodel=large
ARCH_USER_CFLAGS := --target=x86_64-none-elf -mno-red-zone -fPIC

QEMU ?= qemu-system-x86_64
QEMU_SHARE := $(dir $(shell command -v $(QEMU) 2>/dev/null))../share/qemu
QEMU_FIRMWARE ?= $(firstword $(wildcard $(QEMU_SHARE)/edk2-x86_64-code.fd) $(wildcard /usr/share/OVMF/x64/OVMF_CODE*.fd) /usr/share/OVMF/OVMF_CODE*.fd)
QEMU_FIRMWARE_VARS ?= $(firstword $(wildcard $(QEMU_SHARE)/edk2-i386-vars.fd) $(wildcard /usr/share/OVMF/x64/OVMF_VARS*.fd) /usr/share/OVMF/OVMF_VARS*.fd)
# OVMF keeps its variables in the second flash; each build gets its own copy.
QEMU_VARIABLES = file=$(BUILD)/efi-vars.fd
# Booting many distinct test disks fills the persistent EFI boot list.
# Give each test a writable, disposable view of the original variable store.
_check _test-boot _test-release: QEMU_VARIABLES = snapshot=on,file=$(QEMU_FIRMWARE_VARS)
QEMU_UEFI_FLAGS = -drive if=pflash,format=raw,unit=0,readonly=on,file=$(QEMU_FIRMWARE) \
	-drive if=pflash,format=raw,unit=1,$(QEMU_VARIABLES)
ifneq ($(KVM),0)
QEMU_MACHINE_FLAGS = -machine q35,accel=kvm -cpu host,migratable=off $(QEMU_UEFI_FLAGS)
else
QEMU_MACHINE_FLAGS = -machine q35,accel=tcg -cpu max $(QEMU_UEFI_FLAGS)
endif
ARCH_BOOT_DEPS := $(BUILD)/efi-vars.fd
# On an AHCI port, which the kernel has no driver for: the rootfs stays vda.
QEMU_BOOT_FLAGS = -drive if=none,id=aether-boot,file=$(BUILD)/aether.img,format=raw,snapshot=on \
	-device ide-hd,drive=aether-boot,bootindex=0
# q35 is a PCI machine: its virtio devices sit behind a PCI transport, not on
# a virtio-mmio bus, so the disk is a virtio-blk-pci function the driver has to
QEMU_DISK_FLAGS = -drive if=none,id=aether-disk,file="$(DISK)",format=raw \
	-device virtio-blk-pci,drive=aether-disk
# The screen. q35 is a PCI machine, so the display is a PCI function the kernel
# finds by walking the bus, exactly as it finds the disk.
QEMU_GPU_DEFAULT = -vga none -device virtio-gpu-pci
QEMU_GPU_GL = -vga none -device virtio-gpu-gl-pci -display egl-headless
# The same two devices with a screen of a size worth measuring on.
#
QEMU_GPU_DEFAULT_LARGE = -vga none \
	-device virtio-gpu-pci,xres=2560,yres=1440
QEMU_GPU_GL_LARGE = -vga none \
	-device virtio-gpu-gl-pci,xres=2560,yres=1440 -display egl-headless
# WSLg's SDL motion state can clear a held button. GTK sends button
# transitions independently of motion, for relative and absolute pointers.
QEMU_WSL := $(and $(wildcard /dev/dxg),$(wildcard /usr/lib/wsl/lib/libdxcore.so))
QEMU_DISPLAY ?= $(if $(QEMU_WSL),gtk,sdl)
QEMU_GPU_HOSTMEM ?= 512M
QEMU_VENUS ?= auto
QEMU_HAS_VENUS = $(shell $(QEMU) -device virtio-gpu-gl-pci,help 2>/dev/null | grep -w venus)
QEMU_USE_VENUS = $(if $(filter auto,$(QEMU_VENUS)),\
    $(and $(filter 1,$(WITH_USER)),$(filter no-config-VULKAN,$(USER_CONFIG_LABELS)),$(QEMU_HAS_VENUS)),\
    $(filter 1 on,$(QEMU_VENUS)))
QEMU_GPU_RENDER = virtio-gpu-gl-pci$(if $(strip $(QEMU_USE_VENUS)),$(comma)venus=on$(comma)blob=on$(comma)hostmem=$(QEMU_GPU_HOSTMEM))
QEMU_WINDOW_FLAGS = -display $(QEMU_DISPLAY),gl=on$(if $(filter gtk,$(QEMU_DISPLAY)),$(comma)show-menubar=off$(comma)zoom-to-fit=off)
QEMU_GPU_GL_WINDOW = -vga none -device $(QEMU_GPU_RENDER) $(QEMU_WINDOW_FLAGS)

ifneq ($(QEMU_WSL),)
ifeq ($(QEMU_DISPLAY),gtk)
QEMU_WINDOW_ENV = env GDK_GL=gles GDK_BACKEND=$(if $(DISPLAY),x11,wayland)
# The modular GTK backend can retain its EGL surface on the vCPU at reset.
# Limit the callback fix to the emulator, excluding its render server.
QEMU_GTK_FIX := build/host/qemu-gtk-scanout.so
QEMU_WINDOW_COMMAND = ld.so --preload $(abspath $(QEMU_GTK_FIX)) $(shell command -v $(QEMU))
run run-gpu: $(QEMU_GTK_FIX)
$(QEMU_GTK_FIX): user/ports/qemu-venus/gtk-scanout.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -Wall -Wextra -fPIC -shared -Wl,-z,defs $< -o $@ -ldl -l:libEGL.so.1
endif
ifeq ($(strip $(VK_DRIVER_FILES)$(VK_ICD_FILENAMES)),)
QEMU_VULKAN_ENV = $(if $(strip $(QEMU_USE_VENUS)),sh user/ports/qemu-venus/build.sh "$(abspath $(USER_SYSROOT))")
endif
endif
QEMU_BOOT_COMMAND :=
QEMU_BOOT_COMMAND_INITRD :=
# The words the kernel is given. GRUB is the bootloader here and the image rule
# copies the entry below verbatim, so the line is read out of that file rather
AETHER_BOOTARGS := $(shell sed -n 's/^[[:space:]]*linux[[:space:]][^[:space:]]*[[:space:]]*//p' kernel/arch/x86_64/grub.cfg)
CONSOLE_BACKEND := drivers/console/ns16550.c
ARCH_ALL := $(BUILD)/aether.img
# A distribution's GRUB is often BIOS only; build x86_64-efi here.
GRUB_EFI_PREFIX ?= build/host/grub-x86_64-efi
GRUB_MKIMAGE ?= $(GRUB_EFI_PREFIX)/bin/grub-mkimage
BOOT_IMAGE_EXTRA ?=

$(GRUB_MKIMAGE): user/tools/build-grub-efi.sh
	AETHER_GRUB_PREFIX=$(abspath $(GRUB_EFI_PREFIX)) sh user/tools/build-grub-efi.sh x86_64

$(BUILD)/efi-vars.fd:
	@mkdir -p $(dir $@)
	cp $(QEMU_FIRMWARE_VARS) $@
	chmod u+w $@

# INITRAMFS is resolved after mk/userland.mk defines its default path.
.SECONDEXPANSION:
$(BUILD)/boot-configuration: FORCE
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(WITH_USER)' '$(if $(filter 1,$(WITH_USER)),$(abspath $(INITRAMFS)))' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
	@$(RM) $@.tmp

$(BUILD)/aether.img: $(KERNEL_IMAGE) $(BUILD)/boot-configuration $(if $(filter 1,$(WITH_USER)),$$(INITRAMFS)) kernel/arch/x86_64/grub.cfg user/tools/make-boot-image.sh $(GRUB_MKIMAGE)
	sh user/tools/make-boot-image.sh x86_64-efi $@ $(GRUB_MKIMAGE) $(GRUB_EFI_PREFIX)/lib/grub/x86_64-efi kernel/arch/x86_64/grub.cfg $(KERNEL_IMAGE) '$(if $(filter 1,$(WITH_USER)),$(INITRAMFS))' '$(BOOT_IMAGE_EXTRA)'

ARCH_CHECK_BOOT_IMAGE = $(BUILD)/aether.img
