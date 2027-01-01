# Aether build entry point.
#

ARCH ?= x86_64
MODE ?= release
BUILD ?= build/$(ARCH)/$(if $(filter-out qemu-virt,$(AETHER_BOARD)),$(AETHER_BOARD)/)$(MODE)
TOOLCHAIN ?= llvm
HOSTCC ?= cc
PYTHON ?= python3
SMP ?= 4
KVM ?= 1
# Sv32's direct map covers a gigabyte, so an RV32 guest takes less.
# A graphical Java workload needs room for native buffers alongside the heap.
MEMORY ?= $(if $(filter riscv32,$(ARCH)),512M,$(if $(and $(filter 1,$(WITH_USER)),$(filter no-config-LWJGL,$(USER_CONFIG_LABELS))),4G,2G))
QEMU_NETWORK ?= user
QEMU_NET ?= -netdev user,id=net0 -device virtio-net-pci,netdev=net0
QEMU_SOUND ?= $(if $(check_$(CHECK)_sound),$(check_$(CHECK)_sound),-audiodev sdl,id=snd0 -device virtio-sound-pci,audiodev=snd0)
QEMU_EXTRA ?=
DISK ?=
# The self-test build has no userland of its own; its payload is linked in.
WITH_USER ?= $(if $(filter release,$(MODE)),1,0)

ifeq ($(filter $(ARCH),x86_64 aarch64 riscv64 riscv32),)
$(error Unsupported ARCH '$(ARCH)', use x86_64, aarch64, riscv64 or riscv32)
endif

ifeq ($(filter $(MODE),release selftest),)
$(error Unsupported MODE '$(MODE)', use release or selftest)
endif

# The driver selection; a missing file means every default in Kconfig.
CONFIG ?= .config
KCONFIG := $(PYTHON) tools/kconfig.py --arch $(ARCH) --config $(CONFIG)

KERNEL_IMAGE ?= $(BUILD)/Image
ARCH_ALL ?=
ARCH_BOOT_DEPS ?=
QEMU_BOOT_FLAGS ?=
QEMU_INITRD_FLAGS ?=
QEMU_BOOT_COMMAND ?=
QEMU_BOOT_COMMAND_INITRD ?= $(QEMU_BOOT_COMMAND)
# Disk attachment is selected by the architecture's device bus.
QEMU_DISK_FLAGS ?=

include kernel/arch/$(ARCH)/arch.mk

# A verification image is an initramfs like any other, so the default one can
# be replaced wholesale with INITRAMFS=/path/to/archive.cpio.
INITRAMFS ?= $(USER_INITRAMFS)

include mk/kernel.mk
include mk/userland.mk
include mk/tests.mk

QEMU_FLAGS = $(QEMU_MACHINE_FLAGS) $(QEMU_GPU) $(QEMU_BOOT_FLAGS) \
	-smp $(SMP) -m $(MEMORY) -serial mon:stdio \
	$(QEMU_NET) $(QEMU_SOUND) \
	-no-reboot $(QEMU_EXTRA)
ifneq ($(DISK),)
QEMU_FLAGS += $(QEMU_DISK_FLAGS)
endif

.PHONY: all clean run run-gpu run-interactive FORCE
.PHONY: menuconfig defconfig olddefconfig savedefconfig showconfig
menuconfig defconfig olddefconfig savedefconfig:
	@$(KCONFIG) $@

showconfig:
	@$(KCONFIG) show

all: $(KERNEL_IMAGE) $(ARCH_ALL)

ifeq ($(WITH_USER),1)
all: images
QEMU_FLAGS += $(QEMU_INITRD_FLAGS)
QEMU_BOOT_COMMAND = $(QEMU_BOOT_COMMAND_INITRD)
endif

# A boot of the machine as it is meant to be used: on its *rendering* GPU, in a
# window.
run: QEMU_GPU = $(QEMU_GPU_GL_WINDOW)
run-gpu: QEMU_GPU = $(QEMU_GPU_GL_WINDOW)
run run-gpu: all $(ARCH_BOOT_DEPS)
	$(QEMU_WINDOW_ENV) $(QEMU_VULKAN_ENV) $(PYTHON) tools/qemu.py --interactive --log $(BUILD)/boot.log \
		--net-backend $(QEMU_NETWORK) --cpus $(SMP) \
		--boot-command '$(QEMU_BOOT_COMMAND)' -- $(or $(QEMU_WINDOW_COMMAND),$(QEMU)) $(QEMU_FLAGS)

run-interactive: all $(ARCH_BOOT_DEPS)
	$(PYTHON) tools/qemu.py --direct --log $(BUILD)/boot.log \
		--net-backend $(QEMU_NETWORK) --boot-command '' -- $(QEMU) $(QEMU_FLAGS)

clean:
	$(RM) -r $(BUILD)

# The build directory records the toolchain and the flags it was configured
# with; changing any of them invalidates every object that depends on it.
$(BUILD)/configuration: FORCE
	@mkdir -p $(BUILD)
	@printf '%s\n' '$(CC)' '$(KERNEL_CFLAGS)' '$(ARCH_USER_CFLAGS)' '$(LD)' \
		'$(OBJCOPY)' '$(AR)' '$(ARCH)' '$(WITH_USER)' '$(KERNEL_LDFLAGS)' \
		'$(BOARD_INITRAMFS_OFFSET)' '$(BOARD_IMAGE_LIMIT)' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
	@$(RM) $@.tmp
