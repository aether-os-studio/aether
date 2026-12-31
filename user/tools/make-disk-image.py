#!/usr/bin/env python3
"""Assemble the EFI system volume and ext2 root into a GPT disk."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

SECTOR = 512
ALIGNMENT = 1024 * 1024


def aligned(size):
    return (size + ALIGNMENT - 1) // ALIGNMENT * ALIGNMENT


def assemble(esp, root, output):
    volumes = [(esp, "EF00", "Aether EFI"), (root, "8300", "Aether root")]
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        image = Path(tmp) / "disk.img"
        offsets = []
        at = ALIGNMENT
        args = ["sgdisk", "--clear"]
        for index, (path, kind, label) in enumerate(volumes, 1):
            size = path.stat().st_size
            if not size or size % SECTOR:
                raise ValueError(f"{path} must contain whole sectors")
            offsets.append(at)
            start, end = at // SECTOR, (at + size) // SECTOR - 1
            args += [f"--new={index}:{start}:{end}", f"--typecode={index}:{kind}",
                     f"--change-name={index}:{label}"]
            at = aligned(at + size)
        # Leave room for the backup partition array and header.
        with image.open("wb") as disk:
            disk.truncate(at + ALIGNMENT)
        subprocess.run([*args, image], check=True)
        with image.open("r+b") as disk:
            for (path, _, _), offset in zip(volumes, offsets):
                disk.seek(offset)
                with path.open("rb") as source:
                    shutil.copyfileobj(source, disk, ALIGNMENT)
            disk.flush()
            os.fsync(disk.fileno())
        subprocess.run(["sgdisk", "--verify", image], check=True)
        os.replace(image, output)
    print(f"{output} ({output.stat().st_size // ALIGNMENT} MiB)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--efi", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    assemble(args.efi, args.root, args.output)
