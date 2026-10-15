#!/usr/bin/env python3
"""Bundle a raw RISC-V kernel and CPIO into a fixed bootloader image slot."""

import argparse
import struct
from pathlib import Path


def bundle(kernel, initramfs, offset, limit):
    if len(kernel) < 64 or kernel[48:56] != b"RISCV\0\0\0":
        raise ValueError("kernel does not have a RISC-V Image header")
    memory_size = struct.unpack_from("<Q", kernel, 16)[0]
    if offset % 4096 or offset < max(len(kernel), memory_size):
        raise ValueError("initramfs must be page-aligned and beyond the kernel including BSS")
    if initramfs[:6] not in (b"070701", b"070702"):
        raise ValueError("initramfs must be an uncompressed newc CPIO archive")
    if offset + len(initramfs) > limit:
        raise ValueError("kernel and initramfs exceed the bootloader's Image slot")
    output = bytearray(kernel)
    output.extend(bytes(offset - len(output)))
    output.extend(initramfs)
    struct.pack_into("<Q", output, 16, len(output))
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--initramfs", type=Path, required=True)
    parser.add_argument("--offset", type=lambda text: int(text, 0), required=True)
    parser.add_argument("--limit", type=lambda text: int(text, 0), required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        image = bundle(args.kernel.read_bytes(), args.initramfs.read_bytes(),
                       args.offset, args.limit)
    except ValueError as error:
        parser.error(str(error))
    args.output.write_bytes(image)
    print(f"{args.output}: {len(image)} bytes, initramfs at +{args.offset:#x}")


if __name__ == "__main__":
    main()
