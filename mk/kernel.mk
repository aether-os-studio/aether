# Kernel image.
#

KERNEL_CPPFLAGS := -Ikernel/include -Ikernel/arch/$(ARCH)/include -Isys/include
KERNEL_CFLAGS := -std=c11 -O3 -g -ffreestanding -fno-builtin \
	-fno-stack-protector -fno-pic -fno-pie -fno-common -Wall -Wextra \
	-Werror -Wshadow -Wconversion -Wstrict-prototypes -MMD -MP $(ARCH_CFLAGS)
LTO ?= 0
ifneq ($(LTO),0)
KERNEL_CFLAGS += -flto$(if $(filter 1,$(LTO)),,=$(LTO))
endif
KERNEL_ASFLAGS := -g $(filter-out -mgeneral-regs-only,$(ARCH_CFLAGS)) -MMD -MP
KERNEL_LDFLAGS := -nostdlib -static --build-id=none \
	$(if $(AETHER_PHYSICAL_BASE),--defsym=AETHER_PHYSICAL_BASE=$(AETHER_PHYSICAL_BASE)) \
	$(ARCH_KERNEL_LDFLAGS) \
	-T kernel/arch/$(ARCH)/kernel.ld

KERNEL_SOURCES := $(shell find kernel -name '*.c' -not -path 'kernel/arch/*' | sort)
KERNEL_ARCH_SOURCES := $(shell find kernel/arch/$(ARCH) -name '*.c' | sort)
KERNEL_ARCH_ASSEMBLY := $(shell find kernel/arch/$(ARCH) -name '*.S' | sort)
# Shared between the kernel and the userland loader; see docs/EXECUTION.md.
KERNEL_SHARED_SOURCES := sys/libsys/archive.c sys/libsys/image.c

KERNEL_OBJECTS := \
	$(patsubst %.c,$(BUILD)/%.o,$(KERNEL_SOURCES) $(KERNEL_ARCH_SOURCES)) \
	$(patsubst %.S,$(BUILD)/%.S.o,$(KERNEL_ARCH_ASSEMBLY)) \
	$(patsubst %.c,$(BUILD)/kernel-shared/%.o,$(KERNEL_SHARED_SOURCES))

$(BUILD)/%.o: %.c $(BUILD)/configuration
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CPPFLAGS) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD)/%.S.o: %.S $(BUILD)/configuration
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CPPFLAGS) $(KERNEL_ASFLAGS) -c $< -o $@

$(BUILD)/kernel-shared/%.o: %.c $(BUILD)/configuration
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CPPFLAGS) $(KERNEL_CFLAGS) -c $< -o $@

# Extra objects and link flags come from mk/tests.mk, which is what keeps the
# self-test build out of this file: a release kernel is linked from exactly the
$(BUILD)/kernel.elf: $(KERNEL_OBJECTS) kernel/arch/$(ARCH)/kernel.ld $(BUILD)/configuration
	$(LD) $(KERNEL_LDFLAGS) $(KERNEL_EXTRA_LDFLAGS) \
		-Map=$(BUILD)/kernel.map -o $@ $(KERNEL_OBJECTS) $(KERNEL_EXTRA_OBJECTS)

ifneq ($(and $(BOARD_INITRAMFS_OFFSET),$(filter 1,$(WITH_USER))),)
$(BUILD)/kernel.bin: $(BUILD)/kernel.elf
	$(OBJCOPY) -O binary $< $@

$(KERNEL_IMAGE): $(BUILD)/kernel.bin $(INITRAMFS) tools/riscv-image.py
	$(PYTHON) tools/riscv-image.py --kernel $< --initramfs $(INITRAMFS) \
		--offset $(BOARD_INITRAMFS_OFFSET) --limit $(BOARD_IMAGE_LIMIT) --output $@
else
$(KERNEL_IMAGE): $(BUILD)/kernel.elf
	$(OBJCOPY) -O binary $< $@
endif

.PHONY: kernel
kernel: $(KERNEL_IMAGE)

-include $(KERNEL_OBJECTS:.o=.d)
