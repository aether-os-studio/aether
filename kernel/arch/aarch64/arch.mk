ifeq ($(TOOLCHAIN),llvm)
CC := clang
LD := ld.lld
OBJCOPY := llvm-objcopy
AR := llvm-ar
ARCH_CFLAGS := --target=aarch64-none-elf
else ifeq ($(TOOLCHAIN),gcc)
CROSS_COMPILE ?= aarch64-linux-gnu-
CC := $(CROSS_COMPILE)gcc
LD := $(CROSS_COMPILE)ld
OBJCOPY := $(CROSS_COMPILE)objcopy
AR := $(CROSS_COMPILE)ar
else
$(error Unsupported TOOLCHAIN '$(TOOLCHAIN)', use llvm or gcc)
endif
# Kernel C never touches FP/SIMD registers; user state belongs to threads.
ARCH_CFLAGS += -mgeneral-regs-only -mcmodel=small -mno-outline-atomics \
	-DAETHER_ENTROPY_TIMING=1
# The image is PE/COFF linked at zero; the EFI stub applies its relocations.
ARCH_KERNEL_LDFLAGS := -pie --no-dynamic-linker -z notext -z norelro \
	--hash-style=sysv
ARCH_USER_CFLAGS := --target=aarch64-none-elf -mno-outline-atomics

QEMU ?= qemu-system-aarch64
QEMU_CPU ?= max,pauth-impdef=on
QEMU_FIRMWARE ?= $(firstword $(wildcard $(dir $(shell command -v $(QEMU) 2>/dev/null))../share/qemu/edk2-aarch64-code.fd) /usr/share/qemu/edk2-aarch64-code.fd)
QEMU_RNG ?= -object rng-random,id=aether-rng,filename=/dev/urandom \
	-device virtio-rng-pci,rng=aether-rng
# GICv2 is what the Pi 400's GIC-400 is; USB input goes through xHCI.
QEMU_MACHINE_FLAGS = -machine virt,gic-version=2 -cpu $(QEMU_CPU) \
	-bios $(QEMU_FIRMWARE) -device qemu-xhci,id=xhci \
	-device usb-kbd,bus=xhci.0 -device usb-tablet,bus=xhci.0
# There is no SCSI driver: the boot disk is only for the firmware and GRUB.
QEMU_BOOT_FLAGS = -device virtio-scsi-pci,id=aether-scsi \
	-drive if=none,id=aether-boot,file=$(BUILD)/aether.img,format=raw,snapshot=on \
	-device scsi-hd,bus=aether-scsi.0,drive=aether-boot
QEMU_DISK_FLAGS = -drive if=none,id=aether-disk,file="$(DISK)",format=raw \
	-device virtio-blk-pci,drive=aether-disk
QEMU_GPU_DEFAULT = -device virtio-gpu-pci
QEMU_GPU_GL = -device virtio-gpu-gl-pci -display egl-headless
QEMU_GPU_DEFAULT_LARGE = -device virtio-gpu-pci,xres=2560,yres=1440
QEMU_GPU_GL_LARGE = -device virtio-gpu-gl-pci,xres=2560,yres=1440 \
	-display egl-headless
QEMU_GPU_GL_WINDOW = -device virtio-gpu-gl-pci -display sdl,gl=on
QEMU_BOOT_COMMAND :=
QEMU_BOOT_COMMAND_INITRD :=
AETHER_BOOTARGS := $(shell sed -n 's/^[[:space:]]*linux[[:space:]][^[:space:]]*[[:space:]]*//p' kernel/arch/aarch64/grub.cfg)
CONSOLE_BACKEND := drivers/console/ns16550.c drivers/console/pl011.c
ARCH_ALL := $(BUILD)/aether.img
# A distribution's GRUB carries its own platform only; build arm64-efi here.
GRUB_EFI_PREFIX ?= build/host/grub-arm64-efi
GRUB_MKIMAGE ?= $(GRUB_EFI_PREFIX)/bin/grub-mkimage
# Copied to the boot partition root, e.g. the Pi firmware and RPI_EFI.fd.
BOOT_IMAGE_EXTRA ?=

$(GRUB_MKIMAGE): user/tools/build-grub-efi.sh
	AETHER_GRUB_PREFIX=$(abspath $(GRUB_EFI_PREFIX)) sh user/tools/build-grub-efi.sh aarch64

.SECONDEXPANSION:
$(BUILD)/boot-configuration: FORCE
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(WITH_USER)' '$(if $(filter 1,$(WITH_USER)),$(abspath $(INITRAMFS)))' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
	@$(RM) $@.tmp

$(BUILD)/aether.img: $(KERNEL_IMAGE) $(BUILD)/boot-configuration $(if $(filter 1,$(WITH_USER)),$$(INITRAMFS)) kernel/arch/aarch64/grub.cfg user/tools/make-boot-image.sh $(GRUB_MKIMAGE)
	sh user/tools/make-boot-image.sh arm64-efi $@ $(GRUB_MKIMAGE) $(GRUB_EFI_PREFIX)/lib/grub/arm64-efi kernel/arch/aarch64/grub.cfg $(KERNEL_IMAGE) '$(if $(filter 1,$(WITH_USER)),$(INITRAMFS))' '$(BOOT_IMAGE_EXTRA)'

ARCH_CHECK_BOOT_IMAGE = $(BUILD)/aether.img
