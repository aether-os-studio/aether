"""The names one object asks the loader to load, read out of the object.

A distribution's `depend` list is a package manager's record of an install, and
it is not the same thing: Arch's `sed` declares `glibc` and `acl` and asks for
`libattr.so.1`, which is in a third package that nothing names. A root built
from the declared dependencies alone is therefore a root that looks complete
and does not load, so what is asked for is read out of the objects instead --
which is also the only reading that stays true as the packages change
underneath it.

Both tools here need it: `fetch-distro.py` to find out what a package's files
pull in, and `mkimage.py` to carry the libraries an image's own programs need
rather than the whole directory they sit in. What it is called and what it says
is what `readelf -d` says for the same object.
"""

import struct

INTERPRETERS = {
    "x86_64": "ld-linux-x86-64.so.2",
    "aarch64": "ld-linux-aarch64.so.1",
    "riscv32": "ld-linux-riscv32-ilp32d.so.1",
    "riscv64": "ld-linux-riscv64-lp64d.so.1",
}

TARGETS = {
    "x86_64": (64, 62),
    "aarch64": (64, 183),
    "riscv32": (32, 243),
    "riscv64": (64, 243),
}


def elf_class(data):
    """The class of a little-endian ELF object, or None if it is not one."""
    if len(data) < 6 or data[:4] != b"\x7fELF" or data[5] != 1:
        return None
    return {1: 32, 2: 64}.get(data[4])


def needed(path, architecture=None):
    """Read `DT_NEEDED` for an ELF object matching the requested target."""
    try:
        with open(path, "rb") as handle:
            header = handle.read(20)
            width = elf_class(header)
            if width is None or len(header) < 20:
                return []
            if architecture is not None:
                machine, = struct.unpack_from("<H", header, 18)
                if (width, machine) != TARGETS[architecture]:
                    return []
            handle.seek(0)
            data = handle.read()
    except OSError:
        return []
    if len(data) < (64 if width == 64 else 52):
        return []
    if width == 64:
        section, dynamic_entry = "<IIQQQQIIQQ", "<QQ"
        shoff, = struct.unpack_from("<Q", data, 0x28)
        shentsize, shnum, _ = struct.unpack_from("<HHH", data, 0x3A)
    else:
        section, dynamic_entry = "<IIIIIIIIII", "<II"
        shoff, = struct.unpack_from("<I", data, 0x20)
        shentsize, shnum, _ = struct.unpack_from("<HHH", data, 0x2E)
    if shoff == 0 or shnum == 0 or shentsize != struct.calcsize(section):
        return []
    sections = [
        struct.unpack_from(section, data, shoff + index * shentsize)
        for index in range(shnum)
    ]
    # A header unpacks as (name, type, flags, addr, offset, size, link, ...),
    # so `[4]` is where the section starts and `[6]` is what it links to.
    dynamic = next((s for s in sections if s[1] == 6), None)  # SHT_DYNAMIC
    if dynamic is None:
        return []
    strings_off = sections[dynamic[6]][4]  # its string table

    def string(offset):
        return data[offset : data.index(b"\0", offset)].decode()

    found = []
    for offset in range(dynamic[4], dynamic[4] + dynamic[5],
                        struct.calcsize(dynamic_entry)):
        tag, value = struct.unpack_from(dynamic_entry, data, offset)
        if tag == 0:  # DT_NULL ends the list
            break
        if tag == 1:  # DT_NEEDED
            found.append(string(strings_off + value))
    return found


def is_elf(path):
    """Whether `path` is a little-endian ELF object of either class."""
    try:
        with open(path, "rb") as handle:
            head = handle.read(6)
    except OSError:
        return False
    return elf_class(head) is not None
