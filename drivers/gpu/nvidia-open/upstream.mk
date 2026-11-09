include Makefile

# Keep upstream's source lists and flags; RM/KMS execute in a native process.
CFLAGS := $(filter-out -mcmodel=kernel -fno-pic,$(CFLAGS)) \
    --target=$(AETHER_BARE_TRIPLE) $(AETHER_BARE_CFLAGS) \
    -DNV_UNIX -D__aether__ -fPIC

ifneq ($(NV_KERNEL_O),)
# RM keeps upstream's merging script: some lld builds emit dangling section
# symbols for a relocatable link that leaves 30000 sections separate.
$(NV_KERNEL_O): $(firstword $(MAKEFILE_LIST))
endif
