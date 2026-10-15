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
ARCH_LIBC_BUILTINS ?= $(shell path="$$(x86_64-linux-gnu-gcc -print-file-name=libgcc.a 2>/dev/null)"; if ! test -f "$$path"; then path="$$( $(HOSTCC) -print-file-name=libgcc.a 2>/dev/null)"; fi; test -f "$$path" && printf '%s' "$$path")

QEMU ?= qemu-system-x86_64
ifneq ($(KVM),0)
QEMU_MACHINE_FLAGS = -machine q35,accel=kvm -cpu host,migratable=off
else
QEMU_MACHINE_FLAGS = -machine q35,accel=tcg -cpu max
endif
QEMU_BOOT_FLAGS = -cdrom $(BUILD)/aether.iso -boot d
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
# The same device with a window instead of `egl-headless`, for `make run-gpu`:
# both give the guest a host GL context, and the difference is whether there is
QEMU_GPU_GL_WINDOW = -vga none -device virtio-gpu-gl-pci -display sdl,gl=on
QEMU_BOOT_COMMAND :=
QEMU_BOOT_COMMAND_INITRD :=
# The words the kernel is given. GRUB is the bootloader here and the ISO rule
# copies the entry below verbatim, so the line is read out of that file rather
AETHER_BOOTARGS := $(shell sed -n 's/^[[:space:]]*linux[[:space:]][^[:space:]]*[[:space:]]*//p' kernel/arch/x86_64/grub.cfg)
CONSOLE_BACKEND := drivers/console/ns16550.c
ARCH_ALL := $(BUILD)/aether.iso
GRUB_MKRESCUE ?= grub-mkrescue
XORRISO ?= xorriso

# INITRAMFS is resolved after mk/userland.mk defines its default path.
.SECONDEXPANSION:
$(BUILD)/boot-configuration: FORCE
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(WITH_USER)' '$(if $(filter 1,$(WITH_USER)),$(abspath $(INITRAMFS)))' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
	@$(RM) $@.tmp

$(BUILD)/aether.iso: $(KERNEL_IMAGE) $(BUILD)/boot-configuration $(if $(filter 1,$(WITH_USER)),$$(INITRAMFS)) kernel/arch/x86_64/grub.cfg
	@command -v "$(GRUB_MKRESCUE)" >/dev/null 2>&1 || { echo 'Set GRUB_MKRESCUE=/path/to/grub-mkrescue' >&2; exit 1; }
	@command -v "$(XORRISO)" >/dev/null 2>&1 || { echo 'Set XORRISO=/path/to/xorriso' >&2; exit 1; }
	$(RM) -r $(BUILD)/iso
	@mkdir -p $(BUILD)/iso/boot/grub
	cp $(KERNEL_IMAGE) $(BUILD)/iso/boot/aether
	cp kernel/arch/x86_64/grub.cfg $(BUILD)/iso/boot/grub/grub.cfg
	$(if $(filter 1,$(WITH_USER)),cp $(INITRAMFS) $(BUILD)/iso/boot/initramfs.cpio,)
	$(GRUB_MKRESCUE) --xorriso=$(XORRISO) -o $@ $(BUILD)/iso

ARCH_CHECK_BOOT_IMAGE = $(BUILD)/aether.iso
