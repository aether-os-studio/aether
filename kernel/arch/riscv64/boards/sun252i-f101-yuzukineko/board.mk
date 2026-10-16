# SyterKit spinor-boot-rv64i reads 6 MiB from NOR 0xd0000 to PSRAM.
AETHER_PHYSICAL_BASE := 0x40000000
AETHER_TEXT_OFFSET := 0
BOARD_INITRAMFS_OFFSET := 0x100000
BOARD_IMAGE_LIMIT := 0x600000

# The board carries no generator, so the kernel derives entropy from
# the residuals of its own timer (see kernel/arch/*/timing_random.c).
AETHER_ENTROPY_TIMING := 1
