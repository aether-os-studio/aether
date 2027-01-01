# Build native programs and drivers, then assemble the initramfs.

XBSTRAP ?= user/tools/xbstrap.sh
USER_BUILD ?= build/user-native/$(ARCH)
USER_SYSROOT := $(USER_BUILD)/sysroot
USER_INITRAMFS ?= $(USER_BUILD)/initramfs.cpio
USER_SITE := $(USER_BUILD)/bootstrap-site.yml
USER_SOURCE := $(abspath user)
USER_BUILD_ABS := $(abspath $(USER_BUILD))

comma := ,
empty :=
space := $(empty) $(empty)
USER_CONFIG_LABELS := $(shell $(KCONFIG) labels)
ifneq ($(.SHELLSTATUS),0)
$(error tools/kconfig.py cannot read $(CONFIG))
endif
# The freestanding compiler support is shared by these package groups.
ifeq ($(filter-out $(USER_CONFIG_LABELS),config-PORTS config-NGINX config-SQLITE config-APACHEBENCH config-JAVA),)
USER_CONFIG_LABELS += config-COMPILER_RT
endif
USER_BANNED_LABELS := $(subst $(space),$(comma),$(strip \
	$(if $(filter-out x86_64,$(ARCH)),x86_64-only) $(USER_CONFIG_LABELS)))

USER_CONFIG := $(USER_BUILD)/aether.config
$(USER_CONFIG): FORCE
	@$(KCONFIG) resolve -o $@

$(USER_SITE): FORCE $(USER_CONFIG)
	@mkdir -p $(USER_BUILD)
	@printf 'define_options:\n  arch: %s\nlabels:\n  ban: [%s]\n' \
		'$(ARCH)' '$(USER_BANNED_LABELS)' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
	@$(RM) $@.tmp

.PHONY: user user-packages images
user: images

user-packages: $(USER_SITE)
	user/tools/install-packages.sh "$(PYTHON)" "$(XBSTRAP)" \
		"$(USER_SOURCE)" "$(USER_BUILD_ABS)" "$(ARCH)"

$(USER_INITRAMFS): user-packages
	$(PYTHON) user/tools/mkimage.py initramfs --arch $(ARCH) \
		--output $@ --manifest user/images/$(if $(DISK_ROOT),early,initramfs).list \
		--sysroot $(USER_SYSROOT) --config $(USER_CONFIG) \
		$(ROOT_VOLUME_FLAGS) --state $(USER_BUILD)/initramfs.state

images: $(USER_INITRAMFS)

USER_ROOTFS ?= $(USER_BUILD)/rootfs.ext2
DISK_ROOT := $(filter CONFIG_DISK_ROOT=y,$(shell $(KCONFIG) show))
ifneq ($(DISK_ROOT),)
ifneq ($(strip $(ROOT_SERVICE)),)
ROOT_VOLUME_FLAGS = --root-service "$(ROOT_SERVICE)"
else ifneq ($(strip $(DISK)),)
ROOT_VOLUME_FLAGS = --root-volume "$(DISK)"
else
DISK := $(USER_ROOTFS)
ROOT_VOLUME_FLAGS = --root-volume "$(USER_ROOTFS)"
$(USER_INITRAMFS): $(USER_ROOTFS)
endif
endif

.PHONY: rootfs
rootfs: $(USER_ROOTFS)
$(USER_ROOTFS): user-packages
	$(PYTHON) user/tools/mkimage.py rootfs --arch $(ARCH) \
		--output $@ --manifest user/images/rootfs.list --block-size 4096 \
		--sysroot $(USER_SYSROOT) --config $(USER_CONFIG) \
		--state $(USER_BUILD)/rootfs.state

ifneq ($(filter x86_64 aarch64,$(ARCH)),)
DISK_IMAGE ?= $(BUILD)/aether-disk.img
IMAGE_OPTIONS ?=
.PHONY: disk-image _assemble-disk
disk-image:
	@mkdir -p $(BUILD)/disk
	$(KCONFIG) resolve -o $(BUILD)/disk/config
	$(PYTHON) tools/kconfig.py --arch $(ARCH) --config $(BUILD)/disk/config set \
		BLOCKSERVER=y EXT2=y DISK_ROOT=y WESTON_AUTOSTART=y $(IMAGE_OPTIONS)
	$(MAKE) CONFIG=$(BUILD)/disk/config BUILD=$(BUILD)/disk WITH_USER=1 \
		DISK= ROOT_SERVICE= DISK_IMAGE=$(abspath $(DISK_IMAGE)) _assemble-disk

_assemble-disk: all
	$(PYTHON) user/tools/make-disk-image.py --efi $(BUILD)/aether.img \
		--root $(USER_ROOTFS) --output $(DISK_IMAGE)
endif
