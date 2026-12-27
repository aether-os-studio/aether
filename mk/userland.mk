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
		--output $@ --manifest user/images/initramfs.list \
		--sysroot $(USER_SYSROOT) --config $(USER_CONFIG) \
		--state $(USER_BUILD)/initramfs.state

images: $(USER_INITRAMFS)
