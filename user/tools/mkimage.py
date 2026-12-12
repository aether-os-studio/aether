#!/usr/bin/env python3
"""Build the two Aether userland images from the collected package tree.

The userland is split by *when it is needed*, not by which package provides it:

  initramfs  the kernel loads this archive itself. It carries the native
             drivers, the system servers and basic boot and recovery tools.
  rootfs     an ext2 filesystem on the virtio disk. It carries the whole
             installed tree, because it is what "/" becomes.

Both images are described by a manifest in ``user/images``, or by one of its
own in ``user/arch`` where an architecture's image differs. A manifest is a
plain text list of directives, one entry per line::

    # <kind> <destination> <source> [<mode>]
    dir  /bin                 0755
    file /sbin/init.elf       @sysroot/sbin/init.elf
    tree /bin                 @sysroot/usr/bin      0755
    link /bin/sh              bash
    libs /usr/lib             @sysroot/usr/lib

``@sysroot`` resolves to the tree xbstrap collected from the installed
packages, ``@repo`` to this repository and ``@build`` to the directory the
build is writing into (which is how a verification image picks up the program
it is about to run). ``@dist`` is a second such tree, holding packages
unpacked from a distribution rather than built here -- see
``user/tools/fetch-distro.py`` -- and it is a root of its own precisely because
it must never be merged with the first: the two disagree about the C library,
and whichever was unpacked last would answer for both. The same manifest
therefore describes both a CPIO archive and an ext2 filesystem, and a package
moves between the two images by editing one line.

``libs`` is the one directive that names a set rather than a file: it takes
every shared library the packages installed in a directory. Which shared
objects exist is the packages' business and which of them a program asks for is
the program's, so a name written into a manifest is a name that goes on being
written there after the package has stopped installing it -- and the program
that asks for it stops loading. The interpreter is not one of them: a program
names it by absolute path in its own header rather than by name, so it is
placed at that path by a ``file`` line of its own.

A line prefixed ``config CONDITION`` is kept when its Kconfig expression
holds. Write the expression without spaces. ``template DEST SRC [MODE]``
is a ``file`` whose own such lines are filtered.
"""

import argparse
import atexit
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import elf  # noqa: E402
from package_tree import fingerprint, image_path, merge_tree, package_roots
import pacman_db

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools"))
import kconfig  # noqa: E402

# A fixed timestamp keeps the initramfs byte-identical across builds.
EPOCH = 1000000000

# What `libs` collects: a library's name, which is the name a program records
# in its own header when it asks for it.
SHARED_LIBRARY = re.compile(r"lib[^/]*\.so(\.[0-9]+)*")


class ManifestError(Exception):
    pass


def shared_libraries(directory):
    """Every shared library the packages installed in `directory`.

    A missing or empty directory is an error rather than an empty set: an image
    whose programs resolve their libraries by name would build and then fail to
    load a single one of them, which is a failure worth having here, where the
    manifest that asked for them is.
    """
    if not directory.is_dir():
        raise ManifestError(f"'{directory}' is not a directory of installed libraries")
    found = sorted(
        entry for entry in directory.iterdir() if SHARED_LIBRARY.fullmatch(entry.name)
    )
    if not found:
        raise ManifestError(f"'{directory}' holds no shared libraries")
    return found


def closure_libraries(entries, roots, destination):
    """The libraries the manifest's own objects ask for, named as the loader
    asks for them, resolved transitively.

    An image carries the runtime its programs need, and that is not the same
    thing as the directory those libraries are installed in. It was, while the
    system root held this tree's own ports: a hundred files, small enough to
    take whole. With a Linux distribution's userland unpacked into it, the same
    line is every library the distribution installs -- over sixteen hundred of
    them, 1.79 GB -- and an image that carries all of it is an image that
    boots with nothing left over for the guest to run in.

    So what is carried is read out of the objects: each ELF the manifest names,
    and each library that pulls in, for the names in its `DT_NEEDED` list --
    which is the name the loader looks up, whatever file that name is a link
    to. A name that is in no root is reported and skipped rather than refused:
    a library that is present and whose own dependency is not is a library
    that cannot be loaded, and a manifest error here would hide which one.
    """
    directories = []
    for root in roots.values():
        directories += [root / "usr/lib", root / "lib"]

    def resolve(name):
        for directory in directories:
            candidate = directory / name
            if candidate.exists():
                return candidate.resolve()
        return None

    # Every object the manifest stages, and everything under the trees it
    # takes: a module the image carries is one the loader will be asked for.
    pending = []
    for kind, _, payload, _ in entries:
        if payload is None:
            continue
        if kind == "file" and payload.is_file():
            pending.append(payload)
        elif kind == "tree" and payload.is_dir():
            pending += [path for path in payload.rglob("*") if path.is_file()]

    # A name the manifest already carries by a line of its own -- a whole
    # directory it named, most often, which is how systemd's own libraries
    staged = {Path(entry[1]).name for entry in entries}
    found, missing = {}, {}
    while pending:
        object_path = pending.pop()
        if not elf.is_elf(object_path):
            continue
        for name in elf.needed(object_path):
            if name in found:
                continue
            if name in staged:
                found[name] = None
                continue
            resolved = resolve(name)
            found[name] = resolved
            if resolved is None:
                missing[name] = object_path
            else:
                pending.append(resolved)

    # A library the manifest already stages at this destination is not carried
    # twice: the two directories a system root keeps its libraries in are
    destinations = {entry[1] for entry in entries}
    libraries = [
        ("file", f"{destination}/{name}", path, 0o755)
        for name, path in sorted(found.items())
        if path is not None and f"{destination}/{name}" not in destinations
    ]
    return libraries, missing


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


def render_template(source, config):
    """Write `source` with its closed `config` lines dropped; return the copy."""
    global _generated
    if _generated is None:
        _generated = Path(tempfile.mkdtemp(prefix="mkimage-"))
        atexit.register(shutil.rmtree, _generated, True)
    lines = []
    for number, raw in enumerate(source.read_text().splitlines(), start=1):
        fields = raw.split(None, 2)
        if fields and fields[0] == "config":
            if len(fields) < 3:
                raise ManifestError(f"{source}:{number}: incomplete configuration gate")
            try:
                if not kconfig.selects(fields[1], config):
                    continue
            except kconfig.ConfigError as error:
                raise ManifestError(f"{source}:{number}: {error}") from None
            raw = fields[2]
        lines.append(raw)
    output = _generated / f"{len(list(_generated.iterdir()))}-{source.name}"
    output.write_text("\n".join(lines) + "\n")
    return output


def parse_manifest(path, roots, arch="x86_64", config=None):
    """Return a list of (kind, destination, payload, mode) tuples."""
    if config is None:
        config = kconfig.values_for(arch)
    entries = []
    content = path.read_text().replace("{loader}", elf.INTERPRETERS[arch])
    for number, raw in enumerate(content.splitlines(), start=1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        fields = line.split()
        if fields[0] == "arch":
            if len(fields) < 3 or fields[1] not in elf.INTERPRETERS:
                raise ManifestError(f"invalid architecture on line {number}")
            if fields[1] != arch:
                continue
            fields = fields[2:]
        fields = configured(fields, number, config)
        if fields is None:
            continue
        kind = fields[0]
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
                source = render_template(resolve_source(fields[2], roots), config)
                entries.append(("file", fields[1], source, mode))
            elif kind == "tree" and len(fields) in (2, 3, 4):
                destination = fields[1]
                source = resolve_source(fields[2], roots)
                mode = int(fields[3], 8) if len(fields) == 4 else 0o755
                entries.append((kind, destination, source, mode))
            elif kind == "link" and len(fields) == 3:
                entries.append((kind, fields[1], fields[2], 0o777))
            elif kind == "closure" and len(fields) == 2:
                entries.append((kind, fields[1].rstrip("/"), None, 0))
            elif kind == "libs" and len(fields) == 3:
                directory = fields[1].rstrip("/")
                for library in shared_libraries(resolve_source(fields[2], roots)):
                    entries.append(
                        ("file", f"{directory}/{library.name}", library, 0o755)
                    )
            else:
                raise ManifestError(f"malformed directive '{kind}'")
        except ValueError as error:
            raise ManifestError(f"invalid mode on line {number}: {error}") from error

    for kind, destination, _, _ in [e for e in entries if e[0] == "closure"]:
        libraries, missing = closure_libraries(entries, roots, destination)
        entries += libraries
        for name, asker in sorted(missing.items()):
            print(f"note: {asker} asks for {name}, which is in no root", file=sys.stderr)
    return [entry for entry in entries if entry[0] != "closure"]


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

    ownership = {}
    for tree in package_trees:
        merge_tree(tree, root, ownership=ownership)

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
            ownership[image_path(root, destination, follow_last=True)] = (0, 0)
            continue
        if kind == "link":
            if target.exists() or target.is_symlink():
                target.unlink()
            target.symlink_to(payload)
            ownership[target] = (0, 0)
            continue
        if kind == "tree":
            if payload.is_dir():
                merge_tree(payload, root, Path(destination.lstrip('/')), ownership)
            else:
                target.mkdir(parents=True, exist_ok=True)
            continue
        if not payload.is_file():
            raise ManifestError(f"'{payload}' is not a file")
        if target.is_symlink():
            target.unlink()
        shutil.copyfile(payload, target)
        os.chmod(target, mode)
        ownership[target] = (0, 0)
    return ownership


def normalize_timestamps(root):
    for path in sorted(root.rglob("*"), reverse=True):
        os.utime(path, (EPOCH, EPOCH), follow_symlinks=False)
    os.utime(root, (EPOCH, EPOCH))


def compile_schemas(root, compiler):
    """Generate GSettings' installed cache after all packages are merged.

    Distribution archives carry XML; their package-manager installation hook
    normally compiles it. Use the host tool because the image contains a cross
    runtime, and always regenerate so removed schemas cannot survive in a cache.
    """
    for prefix in ("usr/share", "usr/local/share"):
        directory = image_path(root, f"/{prefix}/glib-2.0/schemas",
                               follow_last=True)
        if not directory.is_dir() or not (any(directory.glob("*.gschema.xml")) or
                                          (directory / "gschemas.compiled").exists()):
            continue
        if shutil.which(compiler) is None:
            raise ManifestError(f"GSettings schemas require the host tool: {compiler}")
        subprocess.run([compiler, "--strict", str(directory)], check=True)


def compile_hwdb(root, compiler):
    """Compile the image's hardware rules with a host tool before boot."""
    directories = [image_path(root, f"/{prefix}/udev/hwdb.d", follow_last=True)
                   for prefix in ("usr/lib", "etc")]
    cache = image_path(root, "/usr/lib/udev/hwdb.bin", follow_last=True)
    if not any(directory.is_dir() for directory in directories):
        return
    if shutil.which(compiler) is None:
        raise ManifestError(f"hardware rules require the host tool: {compiler}")
    # Use /etc in a private root so host-specific vendor prefixes cannot leak in.
    with tempfile.TemporaryDirectory() as temporary:
        staging = Path(temporary)
        rules = staging / "etc/udev/hwdb.d"
        rules.mkdir(parents=True)
        for directory in directories:
            if directory.is_dir():
                merge_tree(directory, rules)
        subprocess.run([compiler, "--root", str(staging), "--strict", "update"],
                       check=True)
        generated = staging / "etc/udev/hwdb.bin"
        if generated.exists():
            cache.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(generated, cache)
        else:
            cache.unlink(missing_ok=True)


def prepare_systemd(root, sysusers, journalctl):
    """Finish image-time configuration before recording systemd's update stamp."""
    if not image_path(root, "/usr/lib/systemd/systemd", follow_last=True).is_file():
        return
    for tool in (sysusers, journalctl):
        if shutil.which(tool) is None:
            raise ManifestError(f"systemd image preparation requires the host tool: {tool}")
    subprocess.run([sysusers, "--root", str(root)], check=True,
                   env=dict(os.environ, SOURCE_DATE_EPOCH=str(EPOCH)))
    with tempfile.TemporaryDirectory() as temporary:
        staging = Path(temporary)
        catalogs = staging / "usr/lib/systemd/catalog"
        catalogs.mkdir(parents=True)
        for prefix in ("usr/lib", "usr/local/lib"):
            source = image_path(root, f"/{prefix}/systemd/catalog", follow_last=True)
            if source.is_dir():
                merge_tree(source, catalogs)
        environment = dict(os.environ, SYSTEMD_CATALOG_SOURCES="/usr/lib/systemd/catalog",
                           SYSTEMD_CATALOG="/var/lib/systemd/catalog/database")
        subprocess.run([journalctl, "--root", str(staging), "--update-catalog"],
                       env=environment, check=True)
        generated = staging / "var/lib/systemd/catalog/database"
        cache = image_path(root, "/var/lib/systemd/catalog/database", follow_last=True)
        if generated.exists():
            cache.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(generated, cache)
        else:
            cache.unlink(missing_ok=True)
    for directory in ("etc", "var"):
        stamp = image_path(root, f"/{directory}/.updated", follow_last=True)
        stamp.parent.mkdir(parents=True, exist_ok=True)
        stamp.write_text(f"TIMESTAMP_NSEC={EPOCH * 1000000000}\n")


def compile_mime_database(root, compiler):
    """Generate shared-mime-info's installed database after all packages merge.

    Distribution archives carry XML; their package-manager installation hook
    normally compiles it, and the tools that read it are what decide a file's
    type. A GTK program loading an icon asks by content type, and an SVG is
    `image/svg+xml` only once the glob and root-XML that name it exist: without
    the compiled database the type is `application/octet-stream` and the icon
    is refused as an unrecognized format. Use the host tool because the image
    contains a cross runtime, and always regenerate so removed types cannot
    survive in a cache.
    """
    for prefix in ("usr/share", "usr/local/share"):
        directory = image_path(root, f"/{prefix}/mime", follow_last=True)
        if not directory.is_dir() or not (
            any(directory.glob("packages/*.xml")) or
            (directory / "mime.cache").exists()
        ):
            continue
        if shutil.which(compiler) is None:
            raise ManifestError(f"the MIME database requires the host tool: {compiler}")
        subprocess.run([compiler, str(directory)], check=True)


def extract_tls_trust(root, compiler="trust"):
    """Run the distribution's certificate installation hook with a host tool.

    Only trust policy staged in this image enters the bundle. p11-kit applies
    purpose restrictions and local distrust overrides; copying all PEM blocks
    would discard that policy.
    """
    sources = [image_path(root, path, follow_last=True) for path in (
        "/etc/ca-certificates/trust-source",
        "/usr/share/ca-certificates/trust-source",
    )]
    if not any(source.is_dir() for source in sources):
        return
    if shutil.which(compiler) is None:
        raise ManifestError(f"TLS certificates require the host tool: {compiler}")
    with tempfile.TemporaryDirectory() as temporary:
        work = Path(temporary)
        paths = []
        for index, source in enumerate(sources):
            target = work / str(index) / "aether-image-trust"
            target.mkdir(parents=True)
            if source.is_dir():
                for item in source.rglob("*"):
                    destination = target / item.relative_to(source)
                    if item.is_dir():
                        destination.mkdir(parents=True, exist_ok=True)
                    else:
                        payload = image_path(root, "/" + str(item.relative_to(root)),
                                             follow_last=True)
                        destination.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copyfile(payload, destination)
                        destination.chmod(0o644)
            paths.append(str(target))
        config = work / "config/pkcs11"
        (config / "modules").mkdir(parents=True)
        (config / "pkcs11.conf").write_text("user-config: only\n")
        (config / "modules/image-trust.module").write_text(
            "module: p11-kit-trust.so\ntrust-policy: yes\n"
            "x-init-reserved: paths=" + ":".join(paths) + "\n")
        output = work / "output"
        output.mkdir()
        credentials = {}
        if os.geteuid() == 0:
            # p11-kit deliberately ignores user module configuration for root.
            # Give this isolated, public certificate workspace to its helper.
            import pwd
            nobody = pwd.getpwnam("nobody")
            os.chown(work, nobody.pw_uid, nobody.pw_gid)
            os.chown(output, nobody.pw_uid, nobody.pw_gid)
            credentials = dict(user=nobody.pw_uid, group=nobody.pw_gid,
                               extra_groups=[])
        env = dict(os.environ, XDG_CONFIG_HOME=str(work / "config"))
        env.pop("P11_KIT_NO_USER_CONFIG", None)
        bundles = {"tls-ca-bundle.pem": "pem-bundle"}
        java_certs = image_path(root, "/etc/ssl/certs/java", follow_last=True)
        if java_certs.is_dir():
            bundles["java-cacerts.jks"] = "java-cacerts"
        for name, format_name in bundles.items():
            bundle = output / name
            subprocess.run([
                compiler, "extract", "--quiet", "--overwrite",
                f"--format={format_name}", "--filter=ca-anchors",
                "--filter=pkcs11:token=aether-image-trust",
                "--purpose=server-auth", str(bundle),
            ], check=True, env=env, **credentials)
            destination = image_path(root, "/etc/ca-certificates/extracted/" + name,
                                     follow_last=True)
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(bundle, destination)
            destination.chmod(0o644)
        if "java-cacerts.jks" in bundles:
            link = java_certs / "cacerts"
            link.unlink(missing_ok=True)
            link.symlink_to(os.path.relpath(destination, java_certs))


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


def build_initramfs(entries, output, strip="llvm-strip"):
    """Write a deterministic uncompressed newc archive."""
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        stage(entries, root)
        # Non-runtime symbols are never loaded, but every archive byte occupies RAM.
        # Strip only these staged copies, retaining symbols in the build tree.
        firmware = root / "lib/firmware"
        for path in sorted(root.rglob("*")):
            # Firmware may be ELF too, but its sections are the device's to read.
            if firmware in path.parents:
                continue
            if path.is_file() and not path.is_symlink() and elf.is_elf(path):
                subprocess.run([strip, "--strip-unneeded", str(path)], check=True)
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


def normalize_rootfs_ownership(root, output, debugfs, restored_modes=(), ownership=None):
    """Install manifest files as root, independently of the builder's UID.

    newc entries already use uid/gid zero. mke2fs -d instead inherits the
    staging tree's host ownership, which makes privileged helpers untrusted
    when an unprivileged developer builds the image. Correct inode metadata
    inside the image using package metadata, or root for native/manifest
    files. Host ownership and file modes are left alone.
    """
    with tempfile.NamedTemporaryFile(mode="w", suffix=".debugfs") as commands:
        for path in [root, *sorted(root.rglob("*"))]:
            name = "/" + str(path.relative_to(root)) if path != root else "/"
            if "\n" in name or "\r" in name:
                raise ManifestError(f"unsupported newline in image path: {name!r}")
            # libss uses doubled quotes inside a quoted argument and treats
            # backslashes literally (systemd unit names contain "\\x2d").
            quoted = '"' + name.replace('"', '""') + '"'
            ids = (ownership or {}).get(path, (0, 0))
            for field, value in zip(("uid", "gid"), ids):
                commands.write(f"set_inode_field {quoted} {field} {value}\n")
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
                 debugfs="debugfs", package_trees=(),
                 schema_compiler="glib-compile-schemas",
                 mime_database="update-mime-database", hwdb_compiler="systemd-hwdb",
                 sysusers="systemd-sysusers", journalctl="journalctl",
                 distro_root=None, architecture="x86_64"):
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        ownership = stage(entries, root, package_trees)
        if distro_root is not None:
            pacman_db.prepare(root, distro_root, package_trees[1:], architecture)
        compile_schemas(root, schema_compiler)
        compile_mime_database(root, mime_database)
        compile_hwdb(root, hwdb_compiler)
        prepare_systemd(root, sysusers, journalctl)
        extract_tls_trust(root)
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
        normalize_rootfs_ownership(root, output, debugfs, restored_modes, ownership)
    verify_rootfs(output, e2fsck)
    return blocks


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
    parser.add_argument(
        "--dist-root",
        type=Path,
        help="the tree unpacked from a distribution, reachable as @dist",
    )
    parser.add_argument("--arch", choices=elf.INTERPRETERS, default="x86_64")
    parser.add_argument("--config", type=Path,
                        help="the resolved Kconfig options (default: every default)")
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
    parser.add_argument("--schema-compiler",
                        default=os.environ.get("GLIB_COMPILE_SCHEMAS", "glib-compile-schemas"),
                        help="host glib-compile-schemas for installed GSettings XML")
    parser.add_argument("--mime-database",
                        default=os.environ.get("UPDATE_MIME_DATABASE", "update-mime-database"),
                        help="host update-mime-database for installed MIME XML")
    parser.add_argument("--runtime-root", type=Path,
                        help="complete distribution installation for this image")
    parser.add_argument("--hwdb-compiler", default="systemd-hwdb",
                        help="host compiler for the installed hardware rules")
    parser.add_argument("--sysusers", default="systemd-sysusers",
                        help="host tool for the installed system account rules")
    parser.add_argument("--journalctl", default="journalctl",
                        help="host compiler for the installed journal catalogs")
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
    if options.dist_root is not None:
        roots["@dist"] = options.dist_root.resolve()
    try:
        config = kconfig.values_for(options.arch, options.config)
    except kconfig.ConfigError as error:
        parser.error(str(error))
    entries = parse_manifest(options.manifest, roots, options.arch, config)
    package_trees = []
    if options.runtime_root is not None:
        if not options.runtime_root.is_dir():
            parser.error('the runtime package tree has not been installed')
        package_trees.append(options.runtime_root.resolve())
    if options.package_list is not None:
        if options.packages_root is None:
            parser.error('--package-list requires --packages-root')
        package_trees += package_roots(options.packages_root.resolve(),
                                       options.package_list)
    if package_trees and options.kind != 'rootfs':
        parser.error('complete package trees are only supported for rootfs')
    settings = repr((options.kind, options.arch, options.block_size, options.minimum_blocks,
                     options.mkfs, options.debugfs, options.schema_compiler,
                     options.strip, options.mime_database, options.hwdb_compiler,
                     options.sysusers, options.journalctl)).encode()
    settings += options.manifest.read_bytes() + repr(sorted(config.items())).encode()
    for script in ('mkimage.py', 'package_tree.py', 'pacman_db.py', 'elf.py'):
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
        with tempfile.TemporaryDirectory(dir=options.output.parent) as temporary:
            image = Path(temporary) / 'rootfs.ext2'
            blocks = build_rootfs(
                entries, image, options.block_size, options.minimum_blocks,
                options.mkfs, options.e2fsck, options.debugfs, package_trees,
                options.schema_compiler, options.mime_database, options.hwdb_compiler,
                options.sysusers, options.journalctl,
                distro_root=options.runtime_root, architecture=options.arch)
            image.chmod(0o644)
            os.replace(image, options.output)
        print(f"{options.output}: {len(entries)} directives, {blocks * options.block_size} bytes")
    if options.state is not None:
        options.state.parent.mkdir(parents=True, exist_ok=True)
        temporary = options.state.with_suffix(options.state.suffix + '.tmp')
        temporary.write_text(signature + '\n')
        os.replace(temporary, options.state)


if __name__ == "__main__":
    main()
