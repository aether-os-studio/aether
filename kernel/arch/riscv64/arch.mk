AETHER_BOARD ?= qemu-virt
RISCV_BOARD_DIR := kernel/arch/riscv64/boards/$(AETHER_BOARD)
ifeq ($(filter $(AETHER_BOARD),qemu-virt sun252i-f101-yuzukineko),)
$(error Unsupported AETHER_BOARD '$(AETHER_BOARD)')
endif
include $(RISCV_BOARD_DIR)/board.mk

ifeq ($(TOOLCHAIN),llvm)
CC := clang
LD := ld.lld
OBJCOPY := llvm-objcopy
AR := llvm-ar
ARCH_CFLAGS := --target=riscv64-none-elf
else ifeq ($(TOOLCHAIN),gcc)
CROSS_COMPILE ?= riscv64-linux-gnu-
CC := $(CROSS_COMPILE)gcc
LD := $(CROSS_COMPILE)ld
OBJCOPY := $(CROSS_COMPILE)objcopy
AR := $(CROSS_COMPILE)ar
else
$(error Unsupported TOOLCHAIN '$(TOOLCHAIN)', use llvm or gcc)
endif
# Kernel C never touches FP/vector registers; user state belongs to threads.
ARCH_CFLAGS += -march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany \
	-msmall-data-limit=0 -mno-relax -I$(RISCV_BOARD_DIR) \
	-DAETHER_TEXT_OFFSET=$(AETHER_TEXT_OFFSET)
# A board with no generator of its own has the kernel derive entropy
# from its timer instead; every other board is answered by a device.
AETHER_ENTROPY_TIMING ?= 0
ARCH_CFLAGS += -DAETHER_ENTROPY_TIMING=$(AETHER_ENTROPY_TIMING)

ARCH_USER_CFLAGS := $(filter-out -march=% -mabi=%,$(ARCH_CFLAGS)) -march=rv64gc -mabi=lp64d
RISCV_MMU ?= auto
ifeq ($(filter $(RISCV_MMU),auto sv39 sv48 sv57),)
$(error Unsupported RISCV_MMU '$(RISCV_MMU)')
endif
ARCH_CFLAGS += -DRISCV_MMU_MODE=$(if $(filter sv39,$(RISCV_MMU)),8,$(if $(filter sv48,$(RISCV_MMU)),9,$(if $(filter sv57,$(RISCV_MMU)),10,0)))

QEMU ?= qemu-system-riscv64
QEMU_CPU ?= rv64
QEMU_RNG ?= -object rng-random,id=aether-rng,filename=/dev/urandom \
	-device virtio-rng-device,rng=aether-rng
QEMU_MACHINE_FLAGS = -machine virt -cpu $(QEMU_CPU) \
	-global virtio-mmio.force-legacy=false $(QEMU_RNG)
QEMU_BOOT_FLAGS = -bios default -kernel $(KERNEL_IMAGE) -append '$(AETHER_BOOTARGS)'
QEMU_INITRD_FLAGS = -initrd $(INITRAMFS)
QEMU_BOOT_COMMAND_INITRD :=
QEMU_DISK_FLAGS = -global virtio-mmio.force-legacy=false \
	-drive if=none,id=aether-disk,file="$(DISK)",format=raw \
	-device virtio-blk-device,drive=aether-disk
QEMU_NET = -netdev user,id=net0 -device virtio-net-device,netdev=net0
QEMU_GPU_DEFAULT = -global virtio-mmio.force-legacy=false -device virtio-gpu-device
QEMU_GPU_GL_WINDOW = $(QEMU_GPU_DEFAULT)
AETHER_BOOTARGS ?= init=/usr/lib/systemd/systemd console=ttyS0
