# Test build adapter; inventory and preparation live in tests/suite.py.
TEST_CATALOG_MK := $(BUILD)/tests/catalog.mk
$(TEST_CATALOG_MK): tests/suite.json tests/run.py tests/suite.py
	@mkdir -p $(dir $@)
	$(PYTHON) tests/run.py config --output $@
include $(TEST_CATALOG_MK)

HOST_TEST_CFLAGS := -std=c11 -g -O1 -Wall -Wextra -Werror -fno-builtin -pthread
TEST_OUTPUT := $(BUILD)/tests
SELECTED_TEST_PROGRAMS = $(if $(CHECK),$(check_$(CHECK)_programs),$(TEST_PROGRAMS))
.PHONY: test-host test-tsan _host-build _tsan-build test-list check-programs
test-list:
	$(PYTHON) tests/run.py list
test-host: _host-build
	$(PYTHON) tests/run.py host --build $(BUILD)
test-tsan: _tsan-build
	$(PYTHON) tests/run.py host tsan --build $(BUILD)
_host-build: $(addprefix $(TEST_OUTPUT)/,$(addsuffix _test,$(HOST_NATIVE_CASES)))
_tsan-build: $(addprefix $(TEST_OUTPUT)/,$(addsuffix _tsan,$(TSAN_CASES)))
check-programs: user-packages
	$(if $(SELECTED_TEST_PROGRAMS),$(PYTHON) tests/run.py build --arch $(ARCH) \
		--output $(TEST_OUTPUT) --sysroot $(USER_SYSROOT) $(SELECTED_TEST_PROGRAMS),@true)

ifneq ($(MODE),selftest)
$(TEST_OUTPUT)/main-text.bin: check-programs
	@test -f $@ || { echo "$@ was not produced by tests/run.py build" >&2; exit 1; }
else
# Kernel self-tests only need the freestanding runtime and their payload.
SELFTEST_USER_C := tests/user/main.c $(wildcard sys/libsys/*.c) \
	$(wildcard sys/libsys/arch/$(ARCH)/*.c)
SELFTEST_USER_S := tests/arch/$(ARCH)/user.S sys/libsys/arch/$(ARCH)/syscall.S
SELFTEST_USER_OBJECTS := $(patsubst %.c,$(BUILD)/test-user/%.o,$(SELFTEST_USER_C)) \
	$(patsubst %.S,$(BUILD)/test-user/%.S.o,$(SELFTEST_USER_S))
SELFTEST_USER_FLAGS := -O3 -g -ffreestanding -fno-builtin -fno-stack-protector \
	-fno-common $(ARCH_USER_CFLAGS)

$(BUILD)/test-user/%.o: %.c $(BUILD)/configuration
	@mkdir -p $(dir $@)
	$(CC) -Isys/include $(SELFTEST_USER_FLAGS) -MMD -MP -c $< -o $@

$(BUILD)/test-user/%.S.o: %.S $(BUILD)/configuration
	@mkdir -p $(dir $@)
	$(CC) -Isys/include $(SELFTEST_USER_FLAGS) -MMD -MP -c $< -o $@

$(TEST_OUTPUT)/main.elf: $(SELFTEST_USER_OBJECTS) tests/arch/$(ARCH)/user.ld
	@mkdir -p $(dir $@)
	$(LD) -nostdlib -static --build-id=none -T tests/arch/$(ARCH)/user.ld \
		-o $@ $(SELFTEST_USER_OBJECTS)

$(TEST_OUTPUT)/main-text.bin: $(TEST_OUTPUT)/main.elf
	$(OBJCOPY) -O binary --only-section=.text $< $@

-include $(SELFTEST_USER_OBJECTS:.o=.d)
endif

# Kernel self tests

SELFTEST_BUILD := build/$(ARCH)/selftest
SELFTEST_CPPFLAGS := -DCONFIG_SELFTEST=1 -iquote tests/include
KERNEL_EXTRA_OBJECTS :=
KERNEL_EXTRA_LDFLAGS :=

ifeq ($(MODE),selftest)
SELFTEST_C := $(wildcard tests/kernel/*.c) $(wildcard tests/arch/$(ARCH)/*.c)
SELFTEST_S := tests/arch/$(ARCH)/payload.S tests/arch/$(ARCH)/probe.S

KERNEL_EXTRA_OBJECTS += $(patsubst %.c,$(BUILD)/%.o,$(SELFTEST_C)) \
	$(patsubst %.S,$(BUILD)/%.S.o,$(SELFTEST_S))
KERNEL_EXTRA_LDFLAGS += --wrap=scheduler_idle --wrap=cpu_handle_ipi

$(BUILD)/tests/kernel/%.o: tests/kernel/%.c $(BUILD)/configuration
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CPPFLAGS) $(SELFTEST_CPPFLAGS) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD)/tests/arch/$(ARCH)/%.o: tests/arch/$(ARCH)/%.c $(BUILD)/configuration
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CPPFLAGS) $(SELFTEST_CPPFLAGS) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD)/tests/arch/$(ARCH)/payload.S.o: tests/arch/$(ARCH)/payload.S \
		$(TEST_OUTPUT)/main-text.bin $(BUILD)/configuration
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CPPFLAGS) $(SELFTEST_CPPFLAGS) \
		-DUSER_TEXT_FILE='"$(TEST_OUTPUT)/main-text.bin"' \
		$(KERNEL_ASFLAGS) -c $< -o $@

$(BUILD)/tests/arch/$(ARCH)/probe.S.o: tests/arch/$(ARCH)/probe.S $(BUILD)/configuration
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CPPFLAGS) $(SELFTEST_CPPFLAGS) $(KERNEL_ASFLAGS) -c $< -o $@

# The self-test objects are attached to the kernel link from here.
$(KERNEL_EXTRA_OBJECTS): $(TEST_OUTPUT)/main-text.bin
$(BUILD)/kernel.elf: $(KERNEL_EXTRA_OBJECTS)
endif

.PHONY: test test-boot test-smp test-release _test-boot _test-release
TEST_QEMU_DISPLAY = $(if $(findstring -display,$(QEMU_FLAGS)),,-display none)
TESTS ?= host kernel.boot
test:
	$(PYTHON) tests/run.py run $(TESTS) --arch $(ARCH) --cpus $(SMP) --build $(BUILD)

test-boot:
	$(MAKE) MODE=selftest BUILD=$(SELFTEST_BUILD) _test-boot

test-smp:
	$(PYTHON) tests/run.py run kernel.boot --arch $(ARCH) --cpu-counts 1 2 4 8

test-release:
	$(MAKE) MODE=release WITH_USER=0 BUILD=build/$(ARCH)/release _test-release

_test-boot: $(if $(filter 1,$(TEST_NO_BUILD)),,all $(ARCH_BOOT_DEPS))
	$(PYTHON) tests/run.py qemu --name kernel.boot --log $(BUILD)/boot-$(SMP).log \
		--boot-command '$(QEMU_BOOT_COMMAND)' --test --cpus $(SMP) \
		-- $(QEMU) $(QEMU_FLAGS) $(TEST_QEMU_DISPLAY)

_test-release: $(if $(filter 1,$(TEST_NO_BUILD)),,all $(ARCH_BOOT_DEPS))
	$(PYTHON) tests/run.py qemu --name kernel.release --log $(BUILD)/boot-$(SMP).log \
		--boot-command '$(QEMU_BOOT_COMMAND)' --smoke --cpus $(SMP) \
		-- $(QEMU) $(QEMU_FLAGS) $(TEST_QEMU_DISPLAY)

DISTRO_PACKAGES := bash busybox coreutils util-linux sed curl iputils iperf3 networkmanager iw wpa_supplicant db tcl tk
FS_BLOCK_SIZE ?= 1024
BENCH_DISK_SIZE ?= 32M
CHECKS_DIR := $(abspath $(BUILD))/tests/scenarios
CHECK_MANIFEST = $(CHECKS_DIR)/$(CHECK)/image.list
CHECK_IMAGE = $(CHECKS_DIR)/$(CHECK).cpio
CHECK_IMAGE_FILE = $(if $(check_image_$(CHECK)),$(check_image_$(CHECK)),$(CHECK_IMAGE))
CHECK_DISK = $(if $(check_disk_$(CHECK)),$(check_disk_$(CHECK)),$(CHECKS_DIR)/$(CHECK).raw)
CHECK_ARTIFACT = $(if $(check_artifact_$(CHECK)),$(check_artifact_$(CHECK)),$(CHECK_DISK))
CHECK_IMAGE_COPY = $(CHECKS_DIR)/$(CHECK)$(suffix $(ARCH_CHECK_BOOT_IMAGE))
CHECK_NEEDS_DISK = $(filter $(CHECK),$(DISK_CHECKS))
DISTRO_STAMP = $(USER_DISTROOT)/.distro-packages
CHECK_DIST_ROOT = $(if $(filter $(CHECK),$(DISTRO_CHECKS)),$(USER_DISTROOT),$(USER_RUNTIME_ROOT))
CHECK_MODE = $(if $(filter $(CHECK),$(POWEROFF_CHECKS)),--poweroff,--smoke)
TEST_NETWORK ?= $(QEMU_NETWORK)
QEMU_GPU = $(if $(check_$(CHECK)_gpu),$(check_$(CHECK)_gpu),$(if $(check_$(CHECK)_large),$(if $(check_$(CHECK)_gl),$(QEMU_GPU_GL_LARGE),$(QEMU_GPU_DEFAULT_LARGE)),$(if $(check_$(CHECK)_gl),$(QEMU_GPU_GL),$(QEMU_GPU_DEFAULT))))
ifneq ($(check_$(CHECK)_disk_device),)
# A test may supply the controller that owns the disk's bus.
QEMU_DISK_FLAGS = $(check_$(CHECK)_qemu_extra) -blockdev driver=raw,node-name=aether-disk,file.driver=file,file.filename="$(DISK)" $(if $(filter none,$(check_$(CHECK)_disk_device)),,-device $(check_$(CHECK)_disk_device),drive=aether-disk)
endif
CHECK_QEMU_FLAGS = $(if $(ARCH_CHECK_BOOT_IMAGE),$(subst $(ARCH_CHECK_BOOT_IMAGE),$(CHECK_IMAGE_COPY),$(QEMU_FLAGS)),$(QEMU_FLAGS)) $(if $(check_$(CHECK)_gl),,-display none)
ifneq ($(check_$(CHECK)_network),)
QEMU_NET = $(check_$(CHECK)_network)
endif

.PHONY: check _check _check-disk $(addprefix check-,$(CHECKS))
check:
	@test -n '$(check_$(CHECK)_expect)' || { echo 'usage: make check CHECK=<name>'; echo 'checks: $(CHECKS)'; exit 1; }
	$(MAKE) CHECK=$(CHECK) INITRAMFS=$(CHECK_IMAGE_FILE) DISK=$(if $(CHECK_NEEDS_DISK),$(CHECK_DISK)) _check
$(addprefix check-,$(CHECKS)): check-%:
	$(MAKE) CHECK=$* check

$(DISTRO_STAMP): user/tools/fetch-distro.py tests/suite.json user-packages
	$(PYTHON) user/tools/fetch-distro.py --arch $(ARCH) --root $(USER_DISTROOT) --sysroot $(USER_SYSROOT) --cache $(USER_DISTRO_CACHE) $(DISTRO_PACKAGES)

$(CHECK_IMAGE): tests/suite.json tests/suite.py $(wildcard tests/fixtures/*) $(wildcard user/images/*.list) check-programs $(USER_SITE) $(DISTRO_DEPENDENCIES) $(if $(filter $(CHECK),$(DISTRO_CHECKS)),$(DISTRO_STAMP))
	$(PYTHON) tests/run.py image $(CHECK) --arch $(ARCH) --output $(CHECKS_DIR)/$(CHECK)
	$(PYTHON) user/tools/mkimage.py initramfs --arch $(ARCH) --output $@ --manifest $(CHECK_MANIFEST) --sysroot $(USER_SYSROOT) --build-root $(abspath $(BUILD)) --dist-root $(CHECK_DIST_ROOT)

_check: $(if $(filter 1,$(TEST_NO_BUILD)),,$(KERNEL_IMAGE) $(ARCH_ALL) $(ARCH_BOOT_DEPS) $(CHECK_IMAGE_FILE) $(if $(CHECK_NEEDS_DISK),_check-disk))
	$(if $(ARCH_CHECK_BOOT_IMAGE),@mkdir -p $(dir $(CHECK_IMAGE_COPY)) && cp $(ARCH_CHECK_BOOT_IMAGE) $(CHECK_IMAGE_COPY),@true)
	$(PYTHON) tests/run.py qemu --name check.$(CHECK) --log $(BUILD)/$(CHECK).log \
		--net-backend $(TEST_NETWORK) \
		--boot-command '$(QEMU_BOOT_COMMAND)' $(CHECK_MODE) --cpus $(SMP) \
		$(if $(filter $(CHECK),$(INTERACTIVE_CHECKS)),--console,) \
		$(foreach opt,screendump timeout sendkey mousemove mousewheel,$(if $(check_$(CHECK)_$(opt)),--$(opt) $(check_$(CHECK)_$(opt)),)) \
		$(if $(check_$(CHECK)_sendkey_hold),--sendkey-hold $(check_$(CHECK)_sendkey_hold),) \
		$(if $(check_$(CHECK)_sendkey_after),--sendkey-after '$(check_$(CHECK)_sendkey_after)',) \
		$(if $(check_$(CHECK)_qmp_actions),--qmp-actions $(check_$(CHECK)_qmp_actions),) \
		--expect '$(check_$(CHECK)_expect)' \
		$(if $(check_$(CHECK)_verify),--verify "$(PYTHON) $(check_$(CHECK)_verify) $(CHECK_ARTIFACT)",) \
		-- $(QEMU) $(CHECK_QEMU_FLAGS) $(if $(check_$(CHECK)_disk_device),,$(check_$(CHECK)_qemu_extra))

_check-disk: $(if $(filter $(CHECK),$(ROOTFS_DISK_CHECKS)),$(USER_ROOTFS) check-programs)
	$(PYTHON) tests/run.py disk $(CHECK) --arch $(ARCH) --image $(CHECK_DISK) --rootfs '$(USER_ROOTFS)' --sysroot '$(USER_SYSROOT)' --output '$(TEST_OUTPUT)' --block-size $(FS_BLOCK_SIZE) --bench-size $(BENCH_DISK_SIZE)

test-mmu:
	$(PYTHON) tests/run.py run kernel.boot --arch $(ARCH) --cpus $(SMP) --mmu-modes sv39 sv48 sv57
test-native:
	$(PYTHON) tests/run.py run native --arch $(ARCH) --cpus $(SMP) --qemu '$(QEMU)' --cpu '$(QEMU_CPU)'
test-entropy:
	$(PYTHON) tests/run.py run 'native.entropy*' --arch $(ARCH) --cpus $(SMP) --qemu '$(QEMU)' --cpu '$(QEMU_CPU)'
