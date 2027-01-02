#!/usr/bin/env python3
"""Build an Aether initramfs or ext2 image from a manifest.

Sources may be relative to @repo, @sysroot, or @build. A line prefixed
with config CONDITION is included when the Kconfig expression holds.
A template applies those same conditions to the contents of a file.
"""

import argparse
import atexit
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from package_tree import fingerprint, image_path, merge_tree, package_roots

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools"))
import kconfig  # noqa: E402

# A fixed timestamp keeps the initramfs byte-identical across builds.
EPOCH = 1000000000

class ManifestError(Exception):
    pass


def resolve_source(specification, roots):
    for prefix, root in roots.items():
        if specification.startswith(prefix + "/"):
            return root / specification[len(prefix) + 1 :]
    known = ", ".join(sorted(roots))
    raise ManifestError(f"unsupported source '{specification}' (expected one of {known})")


def configured(fields, number, config):
    """The directive's fields, or None when its `config` gate is closed."""
    if fields[0] != "config":
        return fields
    if len(fields) < 3:
        raise ManifestError(f"incomplete configuration gate on line {number}")
    try:
        return fields[2:] if kconfig.selects(fields[1], config) else None
    except kconfig.ConfigError as error:
        raise ManifestError(f"line {number}: {error}") from None


_generated = None


def volume_service(image):
    """Name the volume exactly as the ext2 driver will advertise it."""
    with image.open("rb") as disk:
        disk.seek(1024)
        sb = disk.read(1024)
    if sb[56:58] != b"\x53\xef" or len(sb) != 1024 or not any(sb[104:120]):
        raise ManifestError(f"{image}: expected an ext2 volume with a UUID")
    return "volume/id/" + sb[104:120].hex()


def template_lines(source, config, volume, parents=()):
    source = source.resolve()
    if source in parents:
        raise ManifestError(f"recursive include of {source}")
    for number, raw in enumerate(source.read_text().splitlines(), start=1):
        fields = raw.split(None, 2)
        if fields and fields[0] == "config":
            active = configured(fields, number, config)
            if not active:
                continue
            raw = active[0]
            fields = raw.split(None, 2)
        if fields and fields[0] == "include":
            if len(fields) != 2:
                raise ManifestError(f"{source}:{number}: expected a template path")
            yield from template_lines(source.parent / fields[1], config, volume,
                                      (*parents, source))
            continue
        if "@root-volume@" in raw:
            if not volume:
                raise ManifestError(f"{source}:{number}: missing root volume")
            raw = raw.replace("@root-volume@", volume)
        yield raw


def render_template(source, config, volume=None):
    """Write `source` with its closed `config` lines dropped; return the copy."""
    global _generated
    if _generated is None:
        _generated = Path(tempfile.mkdtemp(prefix="mkimage-", dir="/tmp"))
        atexit.register(shutil.rmtree, _generated, True)
    lines = template_lines(source, config, volume)
    output = _generated / f"{len(list(_generated.iterdir()))}-{source.name}"
    output.write_text("\n".join(lines) + "\n")
    return output


def parse_manifest(path, roots, arch="x86_64", config=None, volume=None, parents=()):
    """Return a list of (kind, destination, payload, mode) tuples."""
    if config is None:
        config = kconfig.values_for(arch)
    path = path.resolve()
    if path in parents:
        raise ManifestError(f"recursive include of {path}")
    entries = []
    for number, raw in enumerate(path.read_text().splitlines(), start=1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        fields = line.split()
        if fields[0] == "arch":
            if len(fields) < 3 or fields[1] not in kconfig.ARCHITECTURES:
                raise ManifestError(f"invalid architecture on line {number}")
            if fields[1] != arch:
                continue
            fields = fields[2:]
        fields = configured(fields, number, config)
        if fields is None:
            continue
        kind = fields[0]
        if kind == "include" and len(fields) == 2:
            entries.extend(parse_manifest(path.parent / fields[1], roots, arch,
                                          config, volume, (*parents, path)))
            continue
        try:
            if kind == "dir" and len(fields) == 3:
                entries.append((kind, fields[1], None, int(fields[2], 8)))
            elif kind == "file" and len(fields) in (2, 3, 4):
                destination = fields[1]
                source = fields[2] if len(fields) >= 3 else fields[1]
                mode = int(fields[3], 8) if len(fields) == 4 else 0o755
                entries.append(
                    (kind, destination, resolve_source(source, roots), mode)
                )
            elif kind == "template" and len(fields) in (3, 4):
                mode = int(fields[3], 8) if len(fields) == 4 else 0o644
                source = render_template(resolve_source(fields[2], roots), config, volume)
                entries.append(("file", fields[1], source, mode))
            elif kind == "tree" and len(fields) in (2, 3, 4):
                destination = fields[1]
                source = resolve_source(fields[2], roots)
                mode = int(fields[3], 8) if len(fields) == 4 else 0o755
                entries.append((kind, destination, source, mode))
            elif kind == "link" and len(fields) == 3:
                entries.append((kind, fields[1], fields[2], 0o777))
            else:
                raise ManifestError(f"malformed directive '{kind}'")
        except ValueError as error:
            raise ManifestError(f"invalid mode on line {number}: {error}") from error

    return entries


def stage(entries, root, package_trees=()):
    """Materialise the manifest into a directory tree under `root`.

    Every source is checked before anything is written: a manifest that names
    a program the packages did not install is a mistake worth reporting in
    full, not one line at a time.
    """
    missing = []
    for kind, destination, payload, _ in entries:
        if kind == "file" and not payload.is_file():
            missing.append(f"{destination} <- {payload}")
        elif kind == "tree" and not payload.is_dir():
            # A tree is "whatever the packages installed here", so a package
            # that installs nothing is an empty directory rather than an
            # error. Naming a single program that is missing still is.
            print(f"note: {destination} is empty ({payload} does not exist)", file=sys.stderr)
    if missing:
        raise ManifestError(
            "the image refers to files that were not installed:\n  "
            + "\n  ".join(missing)
        )

    for tree in package_trees:
        merge_tree(tree, root)

    directories = {"/": 0o755}

    def ensure_directory(path, mode):
        parts = Path(path.lstrip('/')).parts
        for index in range(1, len(parts) + 1):
            candidate = "/" + str(Path(*parts[:index]))
            directories.setdefault(candidate, mode)

    for kind, destination, payload, mode in entries:
        if not destination.startswith("/"):
            raise ManifestError(f"destination '{destination}' is not absolute")
        if ".." in Path(destination).parts:
            raise ManifestError(f"destination '{destination}' escapes the image")
        ensure_directory(str(Path(destination).parent), 0o755)
        if kind == "dir":
            directories[destination] = mode

    for path, mode in sorted(directories.items()):
        target = image_path(root, path, follow_last=True)
        target.mkdir(parents=True, exist_ok=True)
        os.chmod(target, mode)

    for kind, destination, payload, mode in entries:
        target = image_path(root, destination)
        if kind == "dir":
            continue
        if kind == "link":
            if target.exists() or target.is_symlink():
                target.unlink()
            target.symlink_to(payload)
            continue
        if kind == "tree":
            if payload.is_dir():
                merge_tree(payload, root, Path(destination.lstrip('/')))
            else:
                target.mkdir(parents=True, exist_ok=True)
            continue
        if not payload.is_file():
            raise ManifestError(f"'{payload}' is not a file")
        if target.is_symlink():
            target.unlink()
        shutil.copyfile(payload, target)
        os.chmod(target, mode)


def normalize_timestamps(root):
    for path in sorted(root.rglob("*"), reverse=True):
        os.utime(path, (EPOCH, EPOCH), follow_symlinks=False)
    os.utime(root, (EPOCH, EPOCH))


# ---------------------------------------------------------------------------
# CPIO


def write_cpio_entry(output, name, data, mode, inode):
    if stat.S_ISREG(mode) and data.startswith(b"\x7fELF"):
        # Standard newc permits leading ./ components. Use these rather than
        # nonstandard gaps between records to align ELF bytes for page sharing.
        if len(name.encode()) + 1 > 4096:
            raise ManifestError(f"archive path is too long: {name}")
        while True:
            position = (output.tell() + 110 + len(name.encode()) + 1 + 3) & ~3
            padding = -position % 4096
            if len(name.encode()) + padding + 1 <= 4096:
                break
            # A standard './' directory record advances by 116 bytes without
            # creating a padding file. It normalizes to the archive root.
            write_cpio_entry(output, "./", b"", stat.S_IFDIR | 0o755, 0)
        name = "./" * (padding // 2) + name
    encoded = name.encode() + b"\0"
    fields = (inode, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(encoded), 0)
    if any(value < 0 or value > 0xFFFFFFFF for value in fields):
        raise ManifestError(f"entry exceeds newc field limits: {name}")
    output.write(b"070701" + b"".join(f"{value:08x}".encode() for value in fields))
    output.write(encoded)
    output.write(b"\0" * (-output.tell() % 4))
    output.write(data)
    output.write(b"\0" * (-output.tell() % 4))


def strip_runtime(root, strip):
    # Non-runtime symbols are never loaded, but every archive byte occupies RAM.
    # Strip only these staged copies, retaining symbols in the build tree.
    firmware = root / "lib/firmware"
    for path in sorted(root.rglob("*")):
        # Firmware may be ELF too, but its sections are the device's to read.
        if firmware in path.parents:
            continue
        if path.is_file() and not path.is_symlink():
            with path.open("rb") as stream:
                header = stream.read(18)
            if (len(header) == 18 and header[:4] == b"\x7fELF" and
                    int.from_bytes(header[16:18], "little" if header[5] == 1 else "big")
                    in (2, 3)):
                subprocess.run([strip, "--strip-unneeded", str(path)], check=True)


def build_initramfs(entries, output, strip="llvm-strip"):
    """Write a deterministic uncompressed newc archive."""
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        stage(entries, root)
        strip_runtime(root, strip)
        records = {}
        for path in sorted(root.rglob("*")):
            name = path.relative_to(root).as_posix()
            info = path.lstat()
            if stat.S_ISLNK(info.st_mode):
                records[name] = (os.fsencode(os.readlink(path)), stat.S_IFLNK | 0o777)
            elif stat.S_ISDIR(info.st_mode):
                records[name] = (b"", stat.S_IFDIR | (info.st_mode & 0o7777))
            elif stat.S_ISREG(info.st_mode):
                records[name] = (path.read_bytes(),
                                 stat.S_IFREG | (info.st_mode & 0o7777))
            else:
                raise ManifestError(f"unsupported archive entry: {name}")

    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = output.with_suffix(output.suffix + ".tmp")
    with temporary.open("wb") as stream:
        for inode, (name, (data, mode)) in enumerate(sorted(records.items()), start=1):
            write_cpio_entry(stream, name, data, mode, inode)
        write_cpio_entry(stream, "TRAILER!!!", b"", 0, 0)
        stream.write(b"\0" * (-stream.tell() % 512))
    temporary.replace(output)
    return sum(len(data) for data, _ in records.values())


# ---------------------------------------------------------------------------
# ext2

# The kernel's ext2 implementation rejects extents, 64-bit block numbers,
# metadata checksums, journals and htree directories, so the image is created
ROOTFS_FEATURES = "none,filetype,sparse_super,large_file"
ROOTFS_INODE_SIZE = 256


def verify_rootfs(output, e2fsck):
    """Fail the build when the image is not a filesystem the kernel accepts.

    The kernel refuses a filesystem that is not clean, so a dirty image is a
    build error rather than something to discover at boot.
    """
    if shutil.which(e2fsck) is None:
        print(f"note: {e2fsck} is not installed, skipping the image check", file=sys.stderr)
        return
    result = subprocess.run(
        [e2fsck, "-fn", str(output)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT
    )
    if result.returncode != 0:
        raise ManifestError(
            f"{e2fsck} rejected {output}:\n{result.stdout.decode(errors='replace')}"
        )


def normalize_rootfs_ownership(root, output, debugfs, restored_modes=()):
    """Install manifest files as root, independently of the builder's UID.

    newc entries already use uid/gid zero. mke2fs -d instead inherits the
    staging tree's host ownership, which makes privileged helpers untrusted
    when an unprivileged developer builds the image.
    """
    with tempfile.NamedTemporaryFile(mode="w", suffix=".debugfs") as commands:
        for path in [root, *sorted(root.rglob("*"))]:
            name = "/" + str(path.relative_to(root)) if path != root else "/"
            if "\n" in name or "\r" in name:
                raise ManifestError(f"unsupported newline in image path: {name!r}")
            # libss doubles quotes and treats backslashes literally.
            quoted = '"' + name.replace('"', '""') + '"'
            for field in ("uid", "gid"):
                commands.write(f"set_inode_field {quoted} {field} 0\n")
            if path in restored_modes:
                commands.write(f"set_inode_field {quoted} mode 0{restored_modes[path]:o}\n")
        commands.flush()
        result = subprocess.run(
            [debugfs, "-w", "-f", commands.name, str(output)],
            capture_output=True, text=True,
        )
        errors = [line for line in result.stderr.splitlines()
                  if line and not line.startswith("debugfs ")]
        if result.returncode != 0 or errors:
            raise ManifestError(
                f"{debugfs} could not set image ownership:\n{result.stderr}"
            )


def build_rootfs(entries, output, block_size, minimum_blocks, mkfs, e2fsck,
                 debugfs="debugfs", package_trees=(), strip=None):
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir="/tmp") as temporary:
        root = Path(temporary)
        stage(entries, root, package_trees)
        if strip:
            strip_runtime(root, strip)
        normalize_timestamps(root)
        used = sum(path.lstat().st_size for path in root.rglob("*") if path.is_file())
        # Triple the payload and add room for metadata and inodes, then round up
        # to a whole number of megabytes so the disk geometry stays predictable.
        needed = max(minimum_blocks, (used * 3) // block_size + 1024)
        blocks = (needed + 255) // 256 * 256
        with output.open("wb") as stream:
            stream.truncate(blocks * block_size)
        # mke2fs needs to read execute-only package helpers. Grant read access
        # in the private staging tree, then restore their image modes below.
        restored_modes = {}
        for path in root.rglob('*'):
            mode = path.lstat().st_mode
            if stat.S_ISREG(mode) and not mode & stat.S_IRUSR:
                restored_modes[path] = mode
                path.chmod(stat.S_IMODE(mode) | stat.S_IRUSR)
        try:
            subprocess.run(
                [
                    mkfs,
                    "-q",
                    "-F",
                    "-t",
                    "ext2",
                    "-b",
                    str(block_size),
                    "-I",
                    str(ROOTFS_INODE_SIZE),
                    "-O",
                    ROOTFS_FEATURES,
                    "-L",
                    "aether-root",
                    "-d",
                    str(root),
                    str(output),
                ],
                check=True,
            )
        finally:
            for path, mode in restored_modes.items():
                path.chmod(stat.S_IMODE(mode))
        normalize_rootfs_ownership(root, output, debugfs, restored_modes)
    verify_rootfs(output, e2fsck)
    return blocks


def install_sparse_image(source, output):
    """Copy a completed image while leaving zero ranges unallocated."""
    output.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary_name = tempfile.mkstemp(
        prefix=output.name + ".", suffix=".tmp", dir=output.parent
    )
    os.close(descriptor)
    temporary = Path(temporary_name)
    try:
        subprocess.run(
            ["cp", "--sparse=always", "--reflink=auto", str(source), str(temporary)],
            check=True,
        )
        os.replace(temporary, output)
    finally:
        temporary.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("kind", choices=("initramfs", "rootfs"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument(
        "--sysroot",
        type=Path,
        required=True,
        help="tree collected from the installed packages",
    )
    parser.add_argument(
        "--build-root",
        type=Path,
        help="the directory this build writes into, reachable as @build",
    )
    parser.add_argument("--arch", choices=kconfig.ARCHITECTURES, default="x86_64")
    parser.add_argument("--config", type=Path,
                        help="the resolved Kconfig options (default: every default)")
    location = parser.add_mutually_exclusive_group()
    location.add_argument("--root-volume", type=Path)
    location.add_argument("--root-service")
    parser.add_argument("--block-size", type=int, default=1024)
    parser.add_argument(
        "--minimum-blocks",
        type=int,
        default=16384,
        help="lower bound on the rootfs size in blocks",
    )
    parser.add_argument("--mkfs", default="mkfs.ext2")
    parser.add_argument("--e2fsck", default="e2fsck")
    parser.add_argument("--debugfs", default="debugfs")
    parser.add_argument("--strip", default=os.environ.get("AETHER_STRIP", "llvm-strip"),
                        help="host ELF strip tool for initramfs non-runtime symbols")
    parser.add_argument("--packages-root", type=Path)
    parser.add_argument("--package-list", type=Path,
                        help="names of current xbstrap packages to merge")
    parser.add_argument("--state", type=Path,
                        help="skip rebuilding an unchanged image")
    options = parser.parse_args()

    roots = {
        "@sysroot": options.sysroot.resolve(),
        "@repo": REPO_ROOT,
    }
    if options.build_root is not None:
        roots["@build"] = options.build_root.resolve()
    try:
        config = kconfig.values_for(options.arch, options.config)
    except kconfig.ConfigError as error:
        parser.error(str(error))
    volume = volume_service(options.root_volume) if options.root_volume else options.root_service
    if volume and any(c.isspace() for c in volume):
        parser.error("invalid root volume service name")
    entries = parse_manifest(options.manifest, roots, options.arch, config, volume)
    package_trees = []
    if options.package_list is not None:
        if options.packages_root is None:
            parser.error('--package-list requires --packages-root')
        package_trees += package_roots(options.packages_root.resolve(),
                                       options.package_list)
    if package_trees and options.kind != 'rootfs':
        parser.error('complete package trees are only supported for rootfs')
    settings = repr((options.kind, options.arch, options.block_size, options.minimum_blocks,
                     options.mkfs, options.debugfs, options.e2fsck, options.strip)).encode()
    settings += options.manifest.read_bytes() + repr(sorted(config.items())).encode()
    for script in ('mkimage.py', 'package_tree.py'):
        settings += Path(__file__).with_name(script).read_bytes()
    signature = fingerprint(entries, package_trees, settings) if options.state else None
    if (options.state is not None and options.output.exists() and
        options.state.exists() and options.state.read_text().strip() == signature):
        print(f'{options.output}: installed packages unchanged')
        return
    if options.kind == "initramfs":
        size = build_initramfs(entries, options.output, options.strip)
        print(f"{options.output}: {len(entries)} directives, {size} bytes of payload")
    else:
        options.output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir="/tmp") as temporary:
            image = Path(temporary) / 'rootfs.ext2'
            blocks = build_rootfs(
                entries, image, options.block_size, options.minimum_blocks,
                options.mkfs, options.e2fsck, options.debugfs, package_trees, options.strip)
            image.chmod(0o644)
            install_sparse_image(image, options.output)
        print(f"{options.output}: {len(entries)} directives, {blocks * options.block_size} bytes")
    if options.state is not None:
        options.state.parent.mkdir(parents=True, exist_ok=True)
        temporary = options.state.with_suffix(options.state.suffix + '.tmp')
        temporary.write_text(signature + '\n')
        os.replace(temporary, options.state)


if __name__ == "__main__":
    main()
