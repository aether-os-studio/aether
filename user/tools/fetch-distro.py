#!/usr/bin/env python3
"""Unpack a distribution's packages into a directory, for this system to run.

The tree's own packages are built from source, which is the right way to build
a program against a C library that is being written at the same time. It is
the wrong way to answer a different question: **does a program compiled
elsewhere, against Linux's C library, run on this one?** The program that
answers it is one no compiler here has seen, so it has to come from somewhere
else, and the place it comes from is a distribution's package.

This is the mechanical half of that: given package names, fetch them and
everything they depend on, and unpack the result into one directory. There are
two ways the tree uses it and they differ only in which directory that is. A
root of its own -- `--root build/<arch>/distroot`, laid out the way a
distribution lays one out, beside the tree's -- is what a check reads when it
asks whether one foreign binary runs. The tree's *own* system root is what the
image manifests read, so unpacking there is how a program this tree used to
build is replaced by the distribution's; the skips below are what makes that
safe, since this tree's C library is the thing under test.

Two things are deliberately not unpacked.

The first is the distribution's C library. This tree's *is* a C library -- the
port in `user/ports/glibc` -- and unpacking Arch's over it would replace the
thing under test with the thing it is being compared to, which is the one way
to make the answer meaningless while still looking like a success. Packages
that depend on it are fetched by name and then skipped; their `libc.so.6` is
answered by the tree.

The second is the loader, for the same reason and one more: a distribution's
binaries name `/lib64/ld-linux-x86-64.so.2`, and that name must resolve to the
loader *here*, because the point is what this system does with a foreign
binary's `DT_NEEDED` list. It ships in the same package as the C library, so
excluding that one excludes both. An image supplies the name with a symlink.

usage: fetch-distro.py --root DIR package [package ...]
"""

import argparse
import errno
import fcntl
import filecmp
import hashlib
import http.client
import io
import json
import os
import re
import shutil
import socket
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path, PurePosixPath

# The ELF reader this file shares with `mkimage.py`, which is a plain module
# beside it rather than a package.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import elf  # noqa: E402
from package_tree import (DISTRO_TARGETS, METADATA_FILES, PACKAGE_FILES,
                          image_path, read_ownership, read_package_files, write_ownership)
from pacman_db import LINUX_MODULE_PACKAGES, archive_metadata

DEFAULT_REPOS = ("core", "extra")

# Arch's BusyBox is a static Linux binary and cannot use Aether's libc.
# Debian's glibc-linked package uses the same runtime as the other tools.
BUSYBOX_REPOSITORY = "https://deb.debian.org/debian/pool/main/b/busybox"
BUSYBOX_VERSION = "1.37.0-6+b9"
BUSYBOX_PACKAGES = {
    "riscv64": ("riscv64", "abf119e3d97531fa9aafd9186613ea7fe9bc3f6e64e2b6f05eb8fe7ebdd23492"),
    "aarch64": ("arm64", "38bc174119c9f1f07073d1dc28464b672eb0a1402fdee3022198e3138420e3a0"),
    "x86_64": ("amd64", "b88c3b899e16bf64347d63235128df9efbcf1f964e4841bc9b37d7856bed35bf"),
}


def busybox_package(arch):
    architecture, checksum = BUSYBOX_PACKAGES[arch]
    filename = f"busybox_{BUSYBOX_VERSION}_{architecture}.deb"
    return dict(name="busybox", version=BUSYBOX_VERSION, filename=filename,
                sha256=checksum, depends=["glibc"], provides=[],
                repo="debian", url=f"{BUSYBOX_REPOSITORY}/{filename}")


def repository_url(options, repo, filename):
    mirror, layout = DISTRO_TARGETS[options.arch]
    directory = layout.format(repo=repo, arch=options.arch)
    return f"{(options.mirror or mirror).rstrip('/')}/{directory}/{filename}"

# The distribution's C library, and the loader inside it. See the docstring.
UNPACKED_ELSEWHERE = {"glibc"}

LINUX_ONLY_PATHS = {
    "usr/lib/wine/x86_64-unix/wine-preloader",
}

# A package's own bookkeeping, which belongs to the package manager that
# installed it and not to the system root.
SKIPPED_FILES = re.compile(r"^\.(PKGINFO|BUILDINFO|MTREE|INSTALL)$|^\.INSTALL/")
FILES_FILE = PACKAGE_FILES
PACKAGE_UNPACK_VERSION = 2



class LookupError_(Exception):
    """A package or a dependency of one is not in any repository read."""


class RepositoriesChanged(Exception):
    """The package selection must be rebuilt from the refreshed databases."""


def open_url(url, timeout):
    request = urllib.request.Request(url, headers={"User-Agent": "aether-fetch"})
    return urllib.request.urlopen(request, timeout=timeout)


def progress(message):
    """What a run is doing, as it does it.

    The report at the end is the *result* and goes to standard output; this is
    the other half of a tool whose slowest part is a network it would otherwise
    say nothing about. A run that is downloading a hundred packages looks
    exactly like a run that has stopped, and the one thing that tells them
    apart is the name of what it is on. It flushes: a caller's pipe buffers,
    and the difference between the two is only worth anything while the run is
    still going.
    """
    print(f"fetch-distro: {message}", file=sys.stderr, flush=True)


# How long an address is given to answer before the next one is asked. It is
# not the download's timeout and has nothing to do with how large the file is:
REACH_SECONDS = 5.0


def racing_connector(timeout):
    """`socket.create_connection`, with the addresses raced instead of ordered.

    A name resolves to every address it has, and the host may have a route to
    some of them and none at all to the others, with nothing in the order
    saying which. Taken in turn, the first address tried can sit in `SYN-SENT`
    until the *read* timeout, which is minutes for a file of any size, and
    every file pays it again -- the mirror here answers on IPv4 and the host
    has no IPv6 route, so a fetch of a dozen packages took a quarter of an
    hour and looked like a hang. Racing them is what `curl` does, and this is
    the same idea with less patience: each address gets `REACH_SECONDS`, and
    the connection that works is the one that answers first.
    """

    def connect(address, _timeout=timeout, source_address=None, **_):
        errors = []
        for family, kind, proto, _, sockaddr in socket.getaddrinfo(
            address[0], address[1], 0, socket.SOCK_STREAM
        ):
            candidate = socket.socket(family, kind, proto)
            candidate.settimeout(REACH_SECONDS)
            try:
                if source_address is not None:
                    candidate.bind(source_address)
                candidate.connect(sockaddr)
            except OSError as error:
                errors.append(error)
                candidate.close()
                continue
            # The connection is made; what follows it is the download, and
            # that gets the timeout the caller asked for.
            candidate.settimeout(_timeout)
            return candidate
        raise errors[-1] if errors else OSError(f"no address for {address[0]}")

    return connect


def fetch(url, cache, name, timeout):
    """A file, downloaded once and asked for more than once.

    The second attempt covers the timeout's other end: a body that did not
    finish arriving leaves nothing behind -- the file is written only once it
    is whole -- so the retry is a download and not a repair of one.
    """
    path = cache / name
    if path.exists():
        progress(f"{name} is cached")
        return path
    progress(f"downloading {name}")
    with tempfile.TemporaryDirectory(dir=cache, prefix='.download-') as temporary:
        payload = Path(temporary) / 'payload'

        def download(address):
            with open_url(address, timeout) as response, payload.open('wb') as stream:
                length = getattr(response, 'length', None)
                shutil.copyfileobj(response, stream)
                if length is not None and stream.tell() != length:
                    raise http.client.IncompleteRead(b'', length - stream.tell())

        failure = None
        for _ in range(2):
            try:
                download(url)
            except urllib.error.HTTPError as error:
                if error.code == 404:
                    raise
                error.close()
                failure = error
                continue
            except (OSError, http.client.HTTPException) as error:
                failure = error
                continue
            os.replace(payload, path)
            return path
        raise failure


def read_repo(path, repo):
    """The entries of a repository database, as a list of dicts.

    Some repositories store dependency fields in a separate `depends` file.
    """
    packages = {}
    with tarfile.open(path, "r|gz") as archive:
        for member in archive:
            package, _, filename = member.name.rpartition("/")
            if not member.isfile() or filename not in ("desc", "depends"):
                continue
            text = archive.extractfile(member).read().decode()
            fields, current = packages.setdefault(package, {}), None
            for line in text.splitlines():
                if line.startswith("%") and line.endswith("%"):
                    current = line.strip("%")
                    fields[current] = []
                elif current is not None and line:
                    fields[current].append(line)
    return [
        {
            "name": fields["NAME"][0],
            "version": fields.get("VERSION", [""])[0],
            "filename": fields["FILENAME"][0],
            "sha256": fields.get("SHA256SUM", [None])[0],
            "depends": fields.get("DEPENDS", []),
            "optional": fields.get("OPTDEPENDS", []),
            "provides": fields.get("PROVIDES", []),
            "repo": repo,
        }
        for fields in packages.values() if fields.get("NAME")
    ]


def refresh_repositories(options, repos, cache):
    # Download into a separate directory so a failed check keeps the old indexes.
    with tempfile.TemporaryDirectory(dir=cache, prefix='.repo-refresh-') as temporary:
        updates = {}
        for repo in repos:
            name = f'{options.arch}-{repo}.db'
            url = repository_url(options, repo, f'{repo}.db')
            replacement = fetch(url, Path(temporary), name, options.timeout)
            if not filecmp.cmp(cache / name, replacement, shallow=False):
                if not read_repo(replacement, repo):
                    raise LookupError_(f'{repo}.db contains no packages')
                updates[repo] = replacement
        for repo, replacement in updates.items():
            (cache / f'{options.arch}-{repo}.files').unlink(missing_ok=True)
            os.replace(replacement, cache / replacement.name)
    return list(updates)


def index(entries):
    """Names and provided names, both mapped to the package that answers them.

    A dependency is written either as a package name or as one of the names a
    package says it provides -- `libacl.so=1-64` is how `acl` is reached by
    the programs that link it -- so both have to be looked up the same way.
    """
    by_name, by_provide = {}, {}
    for entry in entries:
        by_name.setdefault(entry["name"], entry)
        for provided in entry["provides"]:
            by_provide.setdefault(dependency_name(provided), entry)
    return by_name, by_provide


def file_providers(path, by_name):
    """Resolve undeclared runtime libraries through repository file lists.

    Optional helpers and plugins often link libraries omitted from DEPENDS
    and PROVIDES. The files database identifies their actual owning package.
    Report whether it covers the package versions selected by the resolver.
    """
    providers = {}
    scores = {}
    pending = {}
    matched = set()
    with tarfile.open(path, 'r|gz') as archive:
        for member in archive:
            directory, separator, kind = member.name.rpartition('/')
            if not member.isfile() or not separator or kind not in ('desc', 'files'):
                continue
            record = pending.setdefault(directory, {})
            record[kind] = archive.extractfile(member).read().decode()
            if 'desc' not in record or 'files' not in record:
                continue
            del pending[directory]
            match = re.search(r'^%NAME%\n([^\n]+)', record['desc'], re.MULTILINE)
            if match is None:
                continue
            entry = by_name.get(match[1])
            if entry is None or directory.removeprefix('./') != f"{entry['name']}-{entry['version']}":
                continue
            matched.add(entry['name'])
            for filename in record['files'].splitlines():
                basename = filename.rsplit('/', 1)[-1]
                if '.so' in basename:
                    # Prefer the system library over copies bundled under
                    # /opt or in an application's private library directory.
                    public = filename in (f'usr/lib/{basename}', f'lib/{basename}')
                    score = (not public, len(Path(filename).parts), entry['name'])
                    if basename not in scores or score < scores[basename]:
                        scores[basename] = score
                        providers[basename] = entry
    return providers, matched == by_name.keys()


def repository_file_providers(options, repo, cache, entries):
    filename = f'{repo}.files'
    cached = f'{options.arch}-{filename}'
    url = repository_url(options, repo, filename)
    was_cached = (cache / cached).exists()
    providers, current = file_providers(fetch(url, cache, cached, options.timeout), entries)
    if not was_cached or current:
        return providers, current
    progress(f'{filename} does not match {repo}.db. Refreshing the file index')
    with tempfile.TemporaryDirectory(dir=cache, prefix='.files-refresh-') as temporary:
        replacement = fetch(url, Path(temporary), cached, options.timeout)
        providers, current = file_providers(replacement, entries)
        os.replace(replacement, cache / cached)
    return providers, current


def dependency_name(requirement):
    """`glibc>=2.38` and `libacl.so=1-64` name `glibc` and `libacl.so`."""
    return re.split(r"[<>=]", requirement, maxsplit=1)[0].strip()


def dependency_index(by_name, by_provide, wanted):
    dependencies = by_provide | by_name
    # A requested package can satisfy virtual dependencies that would
    # otherwise select the distribution's default provider.
    for name in reversed(wanted):
        entry = by_name.get(name)
        if entry is not None:
            for provided in entry['provides']:
                dependencies[dependency_name(provided)] = entry
    return dependencies


def closure(wanted, by_name, dependencies):
    """Everything `wanted` needs, in the order it is safe to unpack.

    The order is the dependency order, because a package's files are unpacked
    over the ones it depends on and nothing should land first and be replaced
    -- which matters for the few packages that ship the same path twice.
    """
    resolved, missing = {}, set()
    visiting = set()

    def visit(name, requested=False):
        if not requested and name in LINUX_MODULE_PACKAGES:
            return
        entry = (by_name.get(name) if requested else None) or dependencies.get(name)
        if entry is None:
            missing.add(name)
            return
        name = entry['name']
        if name in resolved or name in visiting:
            return
        visiting.add(name)
        for requirement in entry["depends"]:
            visit(dependency_name(requirement))
        visiting.discard(name)
        resolved[name] = entry

    for name in wanted:
        visit(name, requested=True)
    return list(resolved.values()), missing


def sonames_in(root):
    """The names the objects under a directory answer to, by file name."""
    return {path.name for path in root.rglob("*.so*")}


def resolves_inside(root, link):
    """Whether following `link` from the root lands on something that exists.

    Both spellings of a link are walked the same way: an absolute one is read
    against the root rather than against `/`, and a relative one against the
    directory it is in -- which is what makes this a question about the root
    and not about the host the root happens to be sitting on. A target that
    walks *outside* the root is left alone: an image that carries it has a link
    to the machine it was built for, which is the one case where the absolute
    form is the only one that means anything.
    """
    current = link
    for _ in range(40):
        if not current.is_symlink():
            return current.exists()
        target = os.readlink(current)
        if target.startswith("/"):
            current = Path(os.path.normpath(root / target.lstrip("/")))
        else:
            current = Path(os.path.normpath(current.parent / target))
        if root != current and root not in current.parents:
            return True
    return False


def drop_dangling_links(root):
    """Remove the links that point at nothing in the root, and name them.

    The build sysroot can retain links from older package installations.
    Runtime trees keep package links intact, including links resolved by
    native packages or by virtual filesystems after boot.
    """
    gone = []
    for path in sorted(root.rglob("*")):
        if not path.is_symlink():
            continue
        # A link written as an absolute path names a path in the *machine* the
        # image becomes rather than a file in the root: `/etc/mtab` is
        if os.readlink(path).startswith("/"):
            continue
        if not resolves_inside(root, path):
            os.unlink(path)
            gone.append(path)
    return gone


def missing_sonames(root, answered, architecture):
    """What the root's objects ask for that nothing in it or the tree answers.

    The second half of the answer is the objects that could not be *asked*.
    A distribution ships files whose mode is deliberate and unreadable --
    `dbus-daemon-launch-helper` is `--x--x---`, setuid -- and a scan that
    stopped at one would end the run there, on a `PermissionError` naming a
    file that is only doing what it was packaged to do. What such a file asks
    for is left unresolved rather than guessed at, and the file is named, which
    is the difference between a gap and a silent one.
    """
    wanted, unreadable = {}, []
    for path in root.rglob("*"):
        if path.is_symlink() or not path.is_file():
            continue
        try:
            needed = elf.needed(path, architecture)
        except OSError:
            unreadable.append(path)
            continue
        for soname in needed:
            if soname not in answered:
                wanted.setdefault(soname, path)
    return wanted, unreadable


def package_needed(root, files, architecture):
    needed = {}
    for filename in sorted(files):
        target = image_path(root, filename)
        if not target.is_file() or target.is_symlink():
            continue
        mode = target.stat().st_mode
        try:
            if not mode & stat.S_IRUSR:
                target.chmod(mode | stat.S_IRUSR)
            for soname in elf.needed(target, architecture):
                needed.setdefault(soname, filename)
        finally:
            if not mode & stat.S_IRUSR:
                target.chmod(mode)
    return needed


def provider_of(soname, by_name, by_provide):
    """The package that answers a soname, if one of them says so.

    A distribution writes a provide as `libattr.so=1-64` -- a name, a soname
    version and a package version run together -- and the loader asks for
    `libattr.so.1`, so the lookup is on the name with the last version taken
    off. Packages that provide the soname outright are asked first.
    """
    stem = re.sub(r"\.\d+$", "", soname)
    return by_provide.get(soname) or by_provide.get(stem) or by_name.get(soname)


def safe_members(archive):
    """The members worth unpacking, refusing anything that escapes the root."""
    for member in archive.getmembers():
        if member.name.startswith("/") or ".." in Path(member.name).parts:
            raise LookupError_(f"archive names a path outside the root: {member.name}")
        if SKIPPED_FILES.match(member.name):
            continue
        yield member


def clear_the_way(root, member):
    """Make the path a member is about to be written to writable.

    An installed system's files are often not writable by their owner --
    `/usr/bin/bashbug` is 0555 -- and a package carries the mode its files have
    there. Unpacking over one of them is what a second run of this tool over a
    root it has already filled does, and it is the one path a root has for
    finishing a run that stopped part way: without this it fails on the mode,
    with a `PermissionError` naming a file the package itself made read-only.
    The extraction puts the mode back, because the archive's is what it sets.

    A symbolic link is left alone: the mode belongs to what it points at, and
    what it points at may be outside the root.
    """
    target = root / member.name
    directories = [p for p in target.parents if p != root and root in p.parents]
    for path in list(reversed(directories)) + [target]:
        if path.is_symlink():
            continue
        try:
            if path.is_dir():
                os.chmod(path, 0o755)
            elif path.exists():
                os.chmod(path, 0o600)
        except OSError:
            # Nothing here is worth stopping for: the extraction is about to
            # say the same thing, about the same path, in its own words.
            pass


def absolute_link(root, member):
    """A member that is a link the extraction will not write, made from where
    the link stands.

    `libkeyutils.so` is a link to `/usr/lib/libkeyutils.so.1`, which says what
    it means on the machine the package was installed on and nothing at all in
    a root that is not `/`: the path resolves against whatever filesystem the
    root is unpacked into, so it dangles on the host and, once an image has
    copied it, dangles in the image too. Named from its own directory it means
    the same thing and means it wherever the root is.

    The extraction cannot be asked for it: `tarfile`'s filter refuses any
    member whose resolved target leaves the destination, which is exactly the
    right rule for an archive and is the rule this member breaks, so the link
    is made here instead. A target outside the root is the one case where the
    absolute form is the only one that means anything, and it is left as it is.
    """
    # Where the target lands is what decides whether the link stays inside:
    # one written from the link's own directory (`../proc/self/mounts`) names
    target = Path(os.path.normpath(root / member.linkname.lstrip("/")))
    link = root / member.name
    clear_the_way(root, member)
    # What is in the way can be a *directory*: a root this tool has filled
    # before, or the tree's own install of the package this one replaces, may
    if link.is_symlink() or link.is_file():
        os.unlink(link)
    elif link.is_dir():
        shutil.rmtree(link)
    link.parent.mkdir(parents=True, exist_ok=True)
    if target != root and root not in target.parents:
        os.symlink(member.linkname, link)
    else:
        os.symlink(os.path.relpath(target, link.parent), link)


def leaves(root, member):
    """Whether the extraction would refuse this member's destination.

    `tarfile` resolves the path it is about to write and refuses one that
    leaves the destination, and a name that is ordinary in the distribution
    can land outside in a root this tool has filled before: a root still
    holding `etc/mtab` as a link to `/proc/self/mounts` is a root where the
    distribution's own `etc/mtab`, a link written from its own directory, is
    refused. Such a member is made by hand instead, which also replaces the
    link that was in the way.
    """
    root = os.path.realpath(root)
    path = os.path.realpath(os.path.join(root, member.name))
    return path != root and not path.startswith(root + os.sep)


def package_archive(path):
    if path.suffix == ".deb":
        payload = subprocess.check_output(["llvm-ar", "p", str(path), "data.tar.xz"])
        return tarfile.open(fileobj=io.BytesIO(payload), mode="r:xz")
    # Arch Linux ARM still compresses its packages with xz.
    return tarfile.open(path, "r:xz" if path.name.endswith(".pkg.tar.xz") else "r:zst")


def unpack(path, root, written, ownership=None, directory_modes=None,
           package_files=None, alpm=None):
    """One package into the root, minus the paths it must not overwrite.

    Skips are by *file* as well as by package, because a package that depends
    on the C library is not itself the C library, and one of them may carry a
    file with one of the names above; what was left out is reported rather
    than left to be discovered later.

    Every name the package puts in the root goes into `written`, which is how
    a later pass tells an object this run unpacked from one an earlier fetch
    left behind.
    """
    skipped = []
    links = []
    with package_archive(path) as archive:
        if alpm is not None:
            alpm.update(archive_metadata(archive))
        members = []
        for member in safe_members(archive):
            if Path(member.name).as_posix() in METADATA_FILES:
                raise ValueError(f'package uses reserved metadata path: {member.name}')
            # The C library itself: `usr/lib/libc.so.6` and the symlink that
            # points at it, whatever either is called.
            # The static Wine preloader requires Linux syscalls before libc
            # is available. Its caller falls back to the dynamic loader.
            if (member.name in LINUX_ONLY_PATHS or
                member.name.startswith(("usr/lib/ld-", "usr/lib/libc.so", "usr/lib/libc-"))):
                skipped.append(member.name)
                continue
            if member.issym() and (
                member.linkname.startswith("/") or leaves(root, member)
            ):
                links.append(member)
                continue
            clear_the_way(root, member)
            members.append(member)
        def package_filter(member, destination):
            # tarfile opens regular files in place. Remove a previous link at
            # the destination so opening the file cannot overwrite its target.
            if member.isfile():
                target = root / member.name
                if target.is_symlink() and target.parent.resolve().is_relative_to(root.resolve()):
                    target.unlink()
            # Retain tar's containment checks, but install guest permissions
            # faithfully. Never chown files on the build host: guest IDs are
            filtered = tarfile.tar_filter(member, destination)
            return filtered.replace(mode=member.mode & 0o7777, uid=None, gid=None,
                                    uname=None, gname=None)

        archive.extractall(root, members=members, filter=package_filter)
    for member in links:
        absolute_link(root, member)
    written.update(member.name for member in members)
    written.update(member.name for member in links)
    if ownership is not None:
        for member in members + links:
            name = Path(member.name).as_posix()
            if member.uid or member.gid:
                ownership[name] = [member.uid, member.gid]
            else:
                ownership.pop(name, None)
    if package_files is not None:
        package_files.update(Path(member.name).as_posix()
                             for member in members + links if Path(member.name).parts)
    if directory_modes is not None:
        for member in members:
            if member.isdir():
                directory_modes[Path(member.name).as_posix()] = member.mode & 0o7777
    return skipped


def write_package_files(root, records):
    (root / FILES_FILE).write_text(json.dumps(records, sort_keys=True) + '\n')


def remove_package_files(root, records, removed, active):
    """Remove paths no remaining package owns, preserving shared files."""
    paths = {
        path for name in removed for path in records.get(name, {}).get('files', [])
        if Path(path).parts
    }
    active_targets = {image_path(root, path) for path in active}
    targets = sorted(((image_path(root, path), path) for path in paths),
                     key=lambda item: len(item[0].parts), reverse=True)
    for target, _ in targets:
        if target in active_targets:
            continue
        for parent in reversed(target.parents):
            if parent != root and root in parent.parents and parent.is_dir():
                parent.chmod(parent.stat().st_mode | 0o700)
        try:
            if target.is_symlink() or target.is_file():
                target.unlink()
            elif target.is_dir():
                target.rmdir()
        except OSError as error:
            if error.errno not in (errno.ENOENT, errno.ENOTEMPTY):
                raise


def copy_file(source, destination, *, follow_symlinks=True):
    """Reflink transaction files when supported, including execute-only helpers."""
    mode = stat.S_IMODE(os.stat(source, follow_symlinks=follow_symlinks).st_mode)
    try:
        if not mode & stat.S_IRUSR:
            os.chmod(source, mode | stat.S_IRUSR)
        try:
            with open(source, 'rb') as original, open(destination, 'wb') as copied:
                fcntl.ioctl(copied.fileno(), 0x40049409, original.fileno())
        except OSError as error:
            if error.errno not in (errno.EXDEV, errno.EOPNOTSUPP, errno.ENOTTY, errno.EINVAL):
                raise
            shutil.copyfile(source, destination)
        shutil.copystat(source, destination)
        os.chmod(destination, mode)
        return destination
    finally:
        if not mode & stat.S_IRUSR:
            os.chmod(source, mode)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("packages", nargs="+", help="the packages to unpack")
    parser.add_argument("--root", type=Path, required=True, help="where to unpack them")
    parser.add_argument("--arch", choices=DISTRO_TARGETS, default="x86_64")
    parser.add_argument("--mirror")
    parser.add_argument("--repo", action="append", default=None, help="default: core, extra")
    parser.add_argument("--cache", type=Path, help="default: beside the root")
    parser.add_argument(
        "--sysroot",
        type=Path,
        help="the tree built here; what it answers is not fetched",
    )
    parser.add_argument(
        "--leave", action="append", default=[], help="a package not to unpack"
    )
    parser.add_argument("--timeout", type=float, default=60, help="seconds per request")
    parser.add_argument('--runtime-root', type=Path,
                        help='replace this tree with only the selected packages')
    parser.add_argument('--packages-root', type=Path)
    parser.add_argument('--package-list', type=Path,
                        help='native packages providing libraries at runtime')
    parser.add_argument('--extra-file', action='append', default=[],
                        metavar='PACKAGE:SOURCE:DESTINATION',
                        help='copy one file from a package without installing it')
    options = parser.parse_args()
    try:
        options.extra_files = [parse_extra_file(item)
                               for item in options.extra_file]
    except ValueError as error:
        parser.error(str(error))
    if options.runtime_root is not None and options.runtime_root.resolve() == options.root.resolve():
        parser.error('--runtime-root must differ from the build sysroot')
    if options.extra_files and options.runtime_root is None:
        parser.error('--extra-file requires --runtime-root')
    return install(options)


def parse_extra_file(value):
    parts = value.split(':')
    if len(parts) != 3 or not parts[0]:
        raise ValueError(f'invalid extra package file: {value!r}')
    source = PurePosixPath(parts[1])
    destination = PurePosixPath(parts[2])
    if (source.is_absolute() or destination.is_absolute() or
            '..' in source.parts or '..' in destination.parts or
            not source.parts or not destination.parts):
        raise ValueError(f'invalid extra package file path: {value!r}')
    return parts[0], source.as_posix(), destination.as_posix()


def install(options):
    # Use the same connection policy for every request in the run.
    socket.create_connection = racing_connector(options.timeout)
    repos = options.repo or list(DEFAULT_REPOS)
    root = options.root.resolve()
    root.mkdir(parents=True, exist_ok=True)
    cache = (options.cache or root.parent / (root.name + "-cache")).resolve()
    cache.mkdir(parents=True, exist_ok=True)
    checked_repositories = False

    def check_repositories(reason):
        nonlocal checked_repositories
        if checked_repositories:
            return
        checked_repositories = True
        progress(f'{reason}. Checking repository databases ({", ".join(repos)})')
        try:
            updated = refresh_repositories(options, repos, cache)
        except (OSError, http.client.HTTPException, tarfile.TarError, LookupError_) as failure:
            progress(f'could not check repository databases: {failure}')
            return
        if updated:
            progress(f'updated repository databases ({", ".join(updated)}). Resolving packages again')
            raise RepositoriesChanged from None
        progress('repository databases are up to date')

    def fetch_package(entry):
        filename = entry['filename']
        repo = entry['repo']
        url = entry.get('url') or repository_url(options, repo, filename)
        try:
            return fetch(url, cache, filename, options.timeout)
        except urllib.error.HTTPError as error:
            if error.code != 404 or repo not in repos:
                raise
            error.close()
            check_repositories(f'{filename} returned HTTP 404')
            if options.arch != 'x86_64':
                raise
        name = entry['name']
        archive_url = f'https://archive.archlinux.org/packages/{name[0]}/{name}/{filename}'
        progress(f'{filename} returned HTTP 404. Trying the package archive')
        return fetch(archive_url, cache, filename, options.timeout)

    # The cache can serve both the image and the standalone check root.
    with (cache / f'.{options.arch}-repos.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        while True:
            entries = []
            for repo in repos:
                url = repository_url(options, repo, f'{repo}.db')
                cached = f'{options.arch}-{repo}.db'
                entries += read_repo(fetch(url, cache, cached, options.timeout), repo)
            try:
                return install_tree(options, root, cache, repos, entries,
                                    fetch_package, check_repositories)
            except RepositoriesChanged:
                continue


def install_tree(options, root, cache, repos, entries, fetch_package, check_repositories):
    replace_runtime = options.runtime_root is not None
    destination = options.runtime_root.resolve() if replace_runtime else root
    destination.parent.mkdir(parents=True, exist_ok=True)
    prefix = '.distro-runtime-' if replace_runtime else '.distro-root-'
    # A 404 can come from an ELF dependency discovered after unpacking.
    with tempfile.TemporaryDirectory(dir=destination.parent, prefix=prefix) as temporary:
        staging = Path(temporary) / 'root'
        records = read_package_files(destination) if replace_runtime else None
        if not replace_runtime or (records is not None and all(
            record.get('unpack_version') == PACKAGE_UNPACK_VERSION and
            all(isinstance(record.get(key), dict) for key in ('needed', 'ownership', 'modes'))
            for record in records.values()
        )):
            shutil.copytree(destination, staging, symlinks=True, copy_function=copy_file)
        else:
            staging.mkdir()
        result = install_snapshot(options, root, cache, repos, entries,
                                  fetch_package, check_repositories, staging)
        if not replace_runtime or result != 0:
            return result
        previous = Path(temporary) / 'previous'
        if destination.exists():
            os.replace(destination, previous)
        try:
            os.replace(staging, destination)
        except OSError:
            if previous.exists():
                os.replace(previous, destination)
            raise
    return 0


def install_snapshot(options, root, cache, repos, entries, fetch_package,
                     check_repositories, scan_root):
    runtime = scan_root if options.runtime_root is not None else None
    by_name, by_provide = index(entries)
    if "busybox" in options.packages:
        by_name["busybox"] = busybox_package(options.arch)
    dependencies = dependency_index(by_name, by_provide, options.packages)
    optional = {}

    excluded = UNPACKED_ELSEWHERE | set(options.leave)
    # An excluded package is still followed: what it depends on is wanted, and
    # `tzdata` arrives that way. Asking for one by name, though, is asking for
    for name in options.packages:
        if name in excluded:
            print(f"fetch-distro: {name} is answered by this tree", file=sys.stderr)
            return 1

    ordered, missing = closure(options.packages, by_name, dependencies)
    record_alpm = runtime is not None and any(entry['name'] == 'pacman' for entry in ordered)
    if missing:
        print(
            "fetch-distro: no package provides " + ", ".join(sorted(missing)),
            file=sys.stderr,
        )
        return 1

    if all(entry["name"] in excluded for entry in ordered):
        print("fetch-distro: nothing to unpack", file=sys.stderr)
        return 1

    # What this tree already answers counts as answered: the whole point is
    # that a foreign binary resolves against the C library here, so a package
    if options.package_list is not None:
        from package_tree import package_roots
        if options.packages_root is None:
            raise ValueError('--package-list requires --packages-root')
        providers = package_roots(options.packages_root, options.package_list)
    else:
        providers = [options.sysroot] if options.sysroot else []
    answered = {path.name for tree in providers for path in tree.rglob('*.so*')}
    old_records = (read_package_files(runtime) or {}) if runtime is not None else {}
    ownership = read_ownership(runtime) if old_records else {}
    directory_modes = {}
    records = {}
    unpacked = {}
    pending, written = [], set()

    actual_owners = {}
    for name, record in sorted(old_records.items(), key=lambda item: item[1].get('order', 0)):
        for filename in record['files']:
            if filename not in record.get('modes', {}):
                actual_owners[image_path(runtime, filename)] = name

    def verified_archive(entry):
        filename = entry['filename']
        path = fetch_package(entry)
        if entry['sha256']:
            with path.open('rb') as stream:
                digest = hashlib.file_digest(stream, 'sha256').hexdigest()
            if digest != entry['sha256']:
                print(f"fetch-distro: {filename} is not the file named", file=sys.stderr)
                return None
        return path

    def install_entry(entry, force=False):
        name = entry['name']
        if name in excluded or (name in unpacked and not force):
            return True
        old = old_records.get(name, {})
        identity = {key: entry.get(key) for key in ('version', 'filename', 'sha256')}
        unpacked[name] = entry
        optional[name] = {
            provider['name']
            for requirement in entry.get('optional', [])
            if (provider := dependencies.get(
                dependency_name(requirement.partition(': ')[0]))) is not None
        }
        if not force and old and all(old.get(key) == value for key, value in identity.items()):
            if old.get('needed_arch') != options.arch:
                old['needed'] = package_needed(runtime, old['files'], options.arch)
                old['needed_arch'] = options.arch
            if record_alpm and 'alpm' not in old:
                path = verified_archive(entry)
                if path is None:
                    return False
                with package_archive(path) as archive:
                    old['alpm'] = archive_metadata(archive)
            records[name] = old
            written.update(old['files'])
            directory_modes.update(old.get('modes', {}))
            return True
        path = verified_archive(entry)
        if path is None:
            return False
        files = set()
        if runtime is None:
            unpack(path, scan_root, written)
        else:
            modes = {}
            ids = {}
            alpm = {} if record_alpm else None
            skipped = unpack(path, runtime, written, ids, modes,
                             package_files=files, alpm=alpm)
            needed = package_needed(runtime, files, options.arch)
            records[name] = dict(identity, files=sorted(files), needed=needed,
                                 needed_arch=options.arch,
                                 modes=modes, ownership=ids,
                                 unpack_version=PACKAGE_UNPACK_VERSION)
            if LINUX_ONLY_PATHS.intersection(skipped):
                records[name]['adapted'] = True
            if alpm is not None:
                records[name]['alpm'] = alpm
            directory_modes.update(modes)
            for filename in files - modes.keys():
                actual_owners[image_path(runtime, filename)] = name
        pending.append((entry, path))
        progress(f"unpacked {name} {entry['version']}")
        return True

    def library_provider(soname, files):
        return provider_of(soname, by_name, by_provide) or files.get(soname)

    def absent_libraries(files):
        if runtime is None:
            return missing_sonames(scan_root, answered | sonames_in(scan_root),
                                   options.arch)
        available = answered | {
            Path(filename).name for record in records.values()
            for filename in record['files'] if '.so' in Path(filename).name
        }
        absent = {}
        for name, record in records.items():
            for soname, filename in record['needed'].items():
                if soname in available:
                    continue
                # Optional modules can link libraries the main package does not need.
                provider = library_provider(soname, files)
                if provider is not None and provider['name'] in optional[name]:
                    continue
                absent[soname] = runtime / filename
        return absent, []

    for entry in ordered:
        if not install_entry(entry):
            return 1

    # Then the objects are asked what they need. A package pulled in here is
    # one nothing declared, which is the case the first pass cannot see.
    progress("the declared packages are unpacked; asking the objects what they need")
    unreadable = []
    by_file = {}
    searched_files = False
    files_match = True
    for _ in range(len(by_name)):
        absent, unreadable = absent_libraries(by_file)
        if not absent:
            break
        if not searched_files and any(
            provider_of(soname, by_name, by_provide) is None for soname in absent
        ):
            searched_files = True
            for repo in repos:
                repo_entries = {name: entry for name, entry in by_name.items()
                                if entry['repo'] == repo}
                if not repo_entries:
                    continue
                providers, current = repository_file_providers(options, repo, cache, repo_entries)
                files_match &= current
                for soname, provider in providers.items():
                    by_file.setdefault(soname, provider)
            absent, unreadable = absent_libraries(by_file)
        if not files_match and any(library_provider(soname, by_file) is None for soname in absent):
            check_repositories('repository file indexes differ from the package databases')
        following = []
        for soname in absent:
            provider = library_provider(soname, by_file)
            if provider is not None and provider["name"] not in unpacked and provider["name"] not in excluded:
                following += closure([provider["name"]], by_name, dependencies)[0]
        if not following:
            break
        for entry in following:
            if not install_entry(entry):
                return 1

    for package_name, source_name, destination_name in options.extra_files:
        entry = by_name.get(package_name)
        if entry is None:
            print(f'fetch-distro: no package named {package_name} provides an extra file',
                  file=sys.stderr)
            return 1
        path = verified_archive(entry)
        if path is None:
            return 1
        with package_archive(path) as archive:
            member = next((candidate for candidate in safe_members(archive)
                           if Path(candidate.name).as_posix().removeprefix('./') ==
                           source_name), None)
            if member is None or not member.isfile():
                print(f'fetch-distro: {package_name} does not contain {source_name}',
                      file=sys.stderr)
                return 1
            target = image_path(runtime, destination_name)
            target.parent.mkdir(parents=True, exist_ok=True)
            if target.is_symlink() or target.is_file():
                target.unlink()
            elif target.exists():
                print(f'fetch-distro: extra file destination is not a file: '
                      f'{destination_name}', file=sys.stderr)
                return 1
            with archive.extractfile(member) as source, target.open('wb') as output:
                shutil.copyfileobj(source, output)
            target.chmod(member.mode & 0o7777)

    if runtime is not None:
        owners = {image_path(runtime, filename): name for name in unpacked for filename in records[name]['files']
                  if filename not in records[name]['modes']}
        final_files = {name: [] for name in unpacked}
        for filename, name in owners.items():
            final_files[name].append(filename)
        for name in unpacked:
            if any(actual_owners.get(path) != name for path in final_files[name]):
                if not install_entry(unpacked[name], force=True):
                    return 1
        active = {filename for record in records.values() for filename in record['files']}
        remove_package_files(runtime, old_records, set(old_records), active)
        ownership = {}
        directory_modes = {}
        for name in unpacked:
            record = records[name]
            directory_modes.update(record['modes'])
            for path in record['files']:
                if path in record['ownership']:
                    ownership[path] = record['ownership'][path]
                else:
                    ownership.pop(path, None)

    # Every download and checksum now belongs to the same repository snapshot.
    for entry, path in pending:
        skipped = unpack(path, root, written)
        note = f", {len(skipped)} path(s) not unpacked" if skipped else ""
        print(f"fetch-distro: {entry['name']} {entry['version']}{note}")
    if runtime is None:
        scan_root = root
    for path in (drop_dangling_links(root) if runtime is None else []):
        print(f"fetch-distro: {path.relative_to(root)} points at nothing in"
              " this root; removed", file=sys.stderr)
    # A dependency installed in a later round can answer an earlier gap.
    # Only report what is still absent from the completed installation.
    unresolved, unreadable = absent_libraries(by_file)
    # A root filled by an earlier fetch carries objects this list does not
    # name, and one of those may ask for a library nothing here provides. That
    missing_here, left_over = {}, {}
    for soname, where in unresolved.items():
        name = where.relative_to(scan_root).as_posix()
        (missing_here if name in written else left_over)[soname] = where
    for soname, where in sorted(missing_here.items()):
        print(f"fetch-distro: nothing in these repositories provides {soname}", file=sys.stderr)
        print(f"fetch-distro:   {where.relative_to(scan_root)} asks for it", file=sys.stderr)
    for soname, where in sorted(left_over.items()):
        print(f"fetch-distro: {where.relative_to(scan_root)} was left in this root by"
              f" an earlier fetch and asks for {soname}", file=sys.stderr)
    for path in unreadable:
        print(
            f"fetch-distro: {path.relative_to(scan_root)} cannot be read, so what it"
            " asks for is not known",
            file=sys.stderr,
        )

    (root / ".distro-packages").write_text(
        "".join(f"{e['name']} {e['version']}\n" for e in sorted(unpacked.values(), key=lambda e: e["name"]))
    )
    if runtime is not None:
        requested = set(options.packages)
        for order, name in enumerate(unpacked):
            entry = unpacked[name]
            record = records[name]
            record.update(order=order, explicit=name in requested, repo=entry['repo'])
            if record_alpm:
                desc = record['alpm']['desc']
                desc.setdefault('DEPENDS', entry['depends'])
                desc.setdefault('PROVIDES', entry['provides'])
        # Later archives make existing parents writable during extraction.
        # Restore the final package directory modes once installation ends.
        for name, mode in sorted(directory_modes.items(), reverse=True):
            path = image_path(runtime, name)
            if path.is_dir() and not path.is_symlink():
                path.chmod(mode)
        shutil.copyfile(root / '.distro-packages', runtime / '.distro-packages')
        write_package_files(runtime, records)
        write_ownership(runtime, ownership)
    return 1 if missing_here else 0


if __name__ == "__main__":
    sys.exit(main())
