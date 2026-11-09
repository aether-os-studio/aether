# Userland: xbstrap builds the packages, then two images are cut from them.
#

XBSTRAP ?= user/tools/xbstrap.sh
# One userland per architecture, shared by every kernel build directory: the
# packages do not depend on MODE, and rebuilding them once per verification
USER_BUILD ?= build/user/$(ARCH)
USER_SYSROOT := $(USER_BUILD)/sysroot
# Packages unpacked from a distribution, which is where the programs that were
# not built here come from. It is a second root and not a part of the first:
USER_DISTROOT := $(USER_BUILD)/distroot
# The downloaded package files, and the repository indexes with them. One cache
# serves both roots: the two are different sets of the same packages, and a
USER_DISTRO_CACHE := $(USER_BUILD)/distro-cache
USER_INITRAMFS ?= $(USER_BUILD)/initramfs.cpio
USER_ROOTFS := $(USER_BUILD)/rootfs.ext2
# The manifest an initramfs is cut from, named as user/ has it: an
# architecture with no distribution to unpack carries the native tree alone.
USER_INITRAMFS_MANIFEST := $(if $(wildcard user/arch/$(ARCH)/initramfs.list),\
	arch/$(ARCH)/initramfs.list,images/initramfs.list)
USER_RUNTIME_ROOT := $(USER_BUILD)/distro-runtime
USER_NATIVE_LIST := $(USER_BUILD)/native-packages.list
USER_SITE := $(USER_BUILD)/bootstrap-site.yml

# xbstrap resolves its source tree from this; giving it absolute paths keeps
# the build working no matter which directory make was invoked from.
USER_SOURCE := $(abspath user)
USER_BUILD_ABS := $(abspath $(USER_BUILD))

# xbstrap caches aggressively: it rebuilds a package when its source or its
# patches change, but a source that lives in this repository has no revision to
IN_TREE_INPUTS := sys drivers posix ambus user/init user/session user/arch \
	user/tools/build-native.sh user/tools/toolchain.sh \
	user/bootstrap.d/10-sources.yml user/bootstrap.d/20-native.yml
# A patch is one of the two ways a port differs from its upstream source, and
# the one xbstrap knows about: it applies `user/patches/<source>` with `git am`
PORT_INPUTS := user/patches \
	user/bootstrap.d/10-sources.yml user/bootstrap.d/30-ports.yml

# What the port overlay is made of. It is every file a build script copies into
# a ported source tree plus the scripts that do the copying: the port's own
OVERLAY_INPUTS := user/ports user/patches user/tools/toolchain.sh \
	$(filter-out user/tools/build-native.sh,$(wildcard user/tools/build-*.sh)) \
	sys/include/aether sys/libdriver/include/aether \
	sys/libsys sys/libdriver sys/libnative sys/libposix/client.c \
	drivers/gpu/libdrmdrv drivers/gpu/nvidia-open/upstream.mk \
	drivers/gpu/nvidia-open/crypto \
	user/bootstrap.d/10-sources.yml user/bootstrap.d/30-ports.yml

# The one part of the overlay that is the C library's own: the sysdeps laid
# over the glibc checkout, and nothing else. It is named apart from the rest
LIBC_INPUTS := user/ports/glibc

# Which packages are in which group is read out of the fragments rather than
# repeated here. A second copy is how the two drift, and a package missing from
BOOTSTRAP_LISTS := $(PYTHON) user/tools/bootstrap-lists.py
IN_TREE_PACKAGES := $(shell $(BOOTSTRAP_LISTS) native-packages)
PORT_PACKAGES := $(shell $(BOOTSTRAP_LISTS) port-packages)
PORT_SOURCES := $(shell $(BOOTSTRAP_LISTS) port-sources)

# A fragment the script cannot read leaves these empty, and dropping an empty
# package list is not a no-op -- it removes the whole xbstrap bookkeeping
ifeq ($(strip $(IN_TREE_PACKAGES)$(PORT_PACKAGES)$(PORT_SOURCES)),)
$(error user/tools/bootstrap-lists.py read no packages from user/bootstrap.d)
endif

# xbstrap leaves empty marker files in every source directory it touches; they
# are bookkeeping, not inputs, so they stay out of the hash.
hash_inputs = $(shell find $(1) -type f ! -name '*.xbstrap' $(2) -print0 2>/dev/null | \
	LC_ALL=C sort -z | xargs -0 -r sha256sum | sha256sum | cut -c1-32)
# The same hash over a set of paths with one subtree left out. The exclusion
# goes to `find` rather than being filtered out of what it prints, because the
hash_inputs_without = $(shell find $(2) -type f ! -name '*.xbstrap' \
	! -path '$(1)/*' -print0 2>/dev/null | LC_ALL=C sort -z | \
	xargs -0 -r sha256sum | sha256sum | cut -c1-32)
IN_TREE_HASH := $(call hash_inputs,$(IN_TREE_INPUTS),! -name distro.list)
PATCH_HASH := $(call hash_inputs,$(PORT_INPUTS))
OVERLAY_SHARED_HASH := $(call hash_inputs_without,$(LIBC_INPUTS),$(OVERLAY_INPUTS))
LIBC_HASH := $(call hash_inputs,$(LIBC_INPUTS))

IN_TREE_STAMP := $(USER_BUILD)/sources-in-tree.stamp
PATCH_STAMP := $(USER_BUILD)/patches.stamp
OVERLAY_STAMP := $(USER_BUILD)/ports-overlay.stamp
LIBC_STAMP := $(USER_BUILD)/libc-overlay.stamp

# Dropping a package's build directory and the marker that says it was
# installed is what xbstrap documents its own `--reset` in terms of.
drop_package = $(RM) -r $(addprefix $(USER_BUILD)/packages/,$(1)) \
	$(addprefix $(USER_BUILD)/pkg-builds/,$(1)) \
	$(addprefix $(USER_SYSROOT)/etc/xbstrap/,$(addsuffix .installed,$(1)))

$(IN_TREE_STAMP): FORCE
	@mkdir -p $(USER_BUILD)
	@printf '%s\n' '$(IN_TREE_HASH)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then \
		echo 'user: in-tree sources changed, rebuilding the native packages'; \
		$(call drop_package,$(IN_TREE_PACKAGES)); \
		cp $@.tmp $@; \
	fi
	@$(RM) $@.tmp

# A changed patch has to be re-applied to a pristine checkout, so the ported
# sources are fetched again from scratch. All of them are, not just the one
$(PATCH_STAMP): FORCE
	@mkdir -p $(USER_BUILD)
	@printf '%s\n' '$(PATCH_HASH)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then \
		echo 'user: port patches changed, re-fetching the ported sources'; \
		$(RM) -r $(addprefix $(USER_SOURCE)/sources/,$(PORT_SOURCES)); \
		$(call drop_package,$(PORT_PACKAGES)); \
		cp $@.tmp $@; \
	fi
	@$(RM) $@.tmp

# The overlay is laid over the checkout every time a ported package is built,
# so nothing here has to be re-fetched: what a change to it invalidates is the
$(OVERLAY_STAMP): FORCE
	@mkdir -p $(USER_BUILD)
	@printf '%s\n' '$(OVERLAY_SHARED_HASH)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then \
		echo 'user: the port overlay changed, rebuilding the ported packages'; \
		$(call drop_package,$(PORT_PACKAGES)); \
		cp $@.tmp $@; \
	fi
	@$(RM) $@.tmp

# And the library's own, which is only reached when the change was to the
# library and the shared rule above has not already dropped it.
$(LIBC_STAMP): FORCE
	@mkdir -p $(USER_BUILD)
	@printf '%s\n' '$(LIBC_HASH)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then \
		echo 'user: the C library changed, rebuilding it alone'; \
		$(call drop_package,glibc); \
		cp $@.tmp $@; \
	fi
	@$(RM) $@.tmp

# The site file is how xbstrap learns which architecture and which build
# variant this directory holds; one build tree per (arch, mode).
# A package of another machine's is useless here, and one a distribution
# provides is only for the architectures that unpack no distribution.
comma := ,
empty :=
space := $(empty) $(empty)
# An option switched off in the configuration bans its `config-NAME` label.
USER_CONFIG_LABELS := $(shell $(KCONFIG) labels)
ifneq ($(.SHELLSTATUS),0)
$(error tools/kconfig.py cannot read $(CONFIG))
endif
USER_BANNED_LABELS := $(subst $(space),$(comma),$(strip \
	$(if $(filter-out x86_64 aarch64,$(ARCH)),desktop-only) \
	$(if $(filter-out x86_64,$(ARCH)),x86_64-only) \
	$(if $(wildcard user/arch/$(ARCH)/distro.list),no-distro-only) \
	$(USER_CONFIG_LABELS)))
# The images read the resolved options from here, rewritten only on change.
USER_CONFIG := $(USER_BUILD)/aether.config
$(USER_CONFIG): FORCE
	@$(KCONFIG) resolve -o $@

$(USER_SITE): FORCE $(USER_CONFIG)
	@mkdir -p $(USER_BUILD)
	@printf 'define_options:\n  arch: %s\n  initramfs_manifest: %s\nlabels:\n  ban: [%s]\n' \
		'$(ARCH)' '$(USER_INITRAMFS_MANIFEST)' \
		'$(USER_BANNED_LABELS)' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
	@$(RM) $@.tmp

.PHONY: user user-packages images host-tools FORCE
user: images

# A host tool a build runs but does not install: `wayland-scanner`, which turns
# a protocol's `.xml` into the C a client compiles against, for the one check
host-tools:
	user/tools/build-wayland-scanner.sh

# xbstrap is incremental, so re-running it is cheap when nothing changed and is
# what makes `make` always reflect the current sources.
user-packages: $(USER_SITE) $(IN_TREE_STAMP) $(PATCH_STAMP) $(OVERLAY_STAMP) \
	$(LIBC_STAMP)
	$(XBSTRAP) -S $(USER_SOURCE) -C $(USER_BUILD_ABS) install --all
	@$(XBSTRAP) -S $(USER_SOURCE) -C $(USER_BUILD_ABS) list-pkgs > $(USER_NATIVE_LIST).tmp
	@cmp -s $(USER_NATIVE_LIST).tmp $(USER_NATIVE_LIST) || cp $(USER_NATIVE_LIST).tmp $(USER_NATIVE_LIST)
	@$(RM) $(USER_NATIVE_LIST).tmp

# Distribution packages populate the SDK and a transactional runtime tree.
# Only the latter enters rootfs, so SDK leftovers never enter the image.
DISTRO_SYSROOT_LIST := user/arch/$(ARCH)/distro.list
DISTRO_SYSROOT_STAMP := $(USER_BUILD)/distro-packages.stamp

# A distribution is optional: an architecture with no package list for it has
# no rootfs to cut, and so no disk either. Its initramfs stands alone.
ifeq ($(wildcard $(DISTRO_SYSROOT_LIST)),)
DISTRO_DEPENDENCIES :=
USER_ROOTFS :=
else
DISTRO_DEPENDENCIES := $(DISTRO_SYSROOT_STAMP)

$(USER_ROOTFS): user-packages $(DISTRO_DEPENDENCIES)
	$(XBSTRAP) -S $(USER_SOURCE) -C $(USER_BUILD_ABS) run rootfs
endif

$(DISTRO_SYSROOT_STAMP): FORCE user-packages
	@mkdir -p $(USER_BUILD)
	@sed -e 's/#.*//' $(DISTRO_SYSROOT_LIST) | awk '{ for (i = 1; i <= NF; i++) print $$i }' | LC_ALL=C sort -u > $@.list.tmp
	@sha256sum $@.list.tmp user/tools/fetch-distro.py \
		user/tools/package_tree.py $(USER_NATIVE_LIST) | sha256sum | cut -c1-32 > $@.tmp
	@if ! cmp -s $@.tmp $@ || test ! -d $(USER_RUNTIME_ROOT); then \
		echo 'user: the distribution package list changed, unpacking it'; \
		$(PYTHON) user/tools/fetch-distro.py --arch $(ARCH) --root $(USER_SYSROOT) \
			--sysroot $(USER_SYSROOT) --cache $(USER_DISTRO_CACHE) \
			--runtime-root $(USER_RUNTIME_ROOT) \
			--packages-root $(USER_BUILD)/packages --package-list $(USER_NATIVE_LIST) \
			$$(cat $@.list.tmp) || exit 1; \
		cp $@.tmp $@; \
	fi
	@$(RM) $@.tmp $@.list.tmp

$(USER_INITRAMFS): user-packages $(DISTRO_DEPENDENCIES)
	$(XBSTRAP) -S $(USER_SOURCE) -C $(USER_BUILD_ABS) run initramfs

images: $(USER_INITRAMFS) $(USER_ROOTFS)
