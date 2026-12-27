"""Merge installed package trees without resolving guest links on the host."""

from collections import deque
import errno
import fcntl
import hashlib
import os
from pathlib import Path
import shutil
import stat

FICLONE = 0x40049409


def copy_file(source, destination):
    """Copy a regular file by sharing its blocks when the filesystem permits."""
    try:
        with source.open('rb') as original, destination.open('wb') as copied:
            fcntl.ioctl(copied.fileno(), FICLONE, original.fileno())
    except OSError as error:
        if error.errno not in (errno.EXDEV, errno.EINVAL, errno.ENOTTY,
                               errno.EOPNOTSUPP):
            raise
        shutil.copyfile(source, destination)
    shutil.copystat(source, destination, follow_symlinks=False)

def package_roots(directory, package_list):
    roots = []
    for line in package_list.read_text().splitlines():
        name = line.split('#', 1)[0].strip()
        if not name:
            continue
        if '/' in name or name in ('.', '..') or any(c.isspace() for c in name):
            raise ValueError(f'invalid package name: {name!r}')
        path = directory / name
        if not path.is_dir():
            raise ValueError(f'package is not installed: {name}')
        roots.append(path)
    return roots


def image_path(root, name, follow_last=False):
    # Strip the guest root before joining: POSIX permits a distinct '//'
    # anchor, which pathlib would otherwise treat as a host absolute path.
    pending = deque(Path(str(name).lstrip('/')).parts)
    resolved = []
    links = 0
    while pending:
        part = pending.popleft()
        if part in ('/', '.'):
            continue
        if part == '..':
            if not resolved:
                raise ValueError(f'path escapes image: {name}')
            resolved.pop()
            continue
        candidate = root.joinpath(*resolved, part)
        if candidate.is_symlink() and (pending or follow_last):
            links += 1
            if links > 40:
                raise ValueError(f'symlink loop in image: {name}')
            target = os.readlink(candidate)
            if target.startswith('/'):
                resolved.clear()
            pending.extendleft(reversed(Path(target.lstrip('/')).parts))
        else:
            resolved.append(part)
    return root.joinpath(*resolved)


def merge_tree(source, root, destination=Path('.')):
    target = image_path(root, destination, follow_last=True)
    if target.exists() and not target.is_dir():
        target.unlink()
    target.mkdir(parents=True, exist_ok=True)
    for entry in sorted(source.iterdir()):
        name = destination / entry.name
        mode = entry.lstat().st_mode
        if stat.S_ISDIR(mode):
            merge_tree(entry, root, name)
            continue
        target = image_path(root, name)
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.is_symlink() or target.is_file():
            target.unlink()
        elif target.is_dir():
            shutil.rmtree(target)
        if stat.S_ISLNK(mode):
            target.symlink_to(os.readlink(entry))
        elif stat.S_ISREG(mode):
            # Packages can ship execute-only helpers. The builder owns the
            # extracted file and restores its packaged mode after reading it.
            try:
                copy_file(entry, target)
            except PermissionError:
                entry.chmod(stat.S_IMODE(mode) | stat.S_IRUSR)
                try:
                    copy_file(entry, target)
                finally:
                    entry.chmod(stat.S_IMODE(mode))
            shutil.copystat(entry, target)
        else:
            raise ValueError(f'unsupported package file: {entry}')
    os.chmod(image_path(root, destination, follow_last=True),
             stat.S_IMODE(source.stat().st_mode))


def fingerprint(entries, package_trees, settings):
    digest = hashlib.sha256(settings)
    seen = set()

    def record(path):
        if path in seen:
            return
        seen.add(path)
        info = path.lstat()
        digest.update(str(path).encode())
        digest.update(str((info.st_mode, info.st_size, info.st_mtime_ns)).encode())
        if path.is_symlink():
            digest.update(os.readlink(path).encode())

    for root in package_trees:
        record(root)
        for path in sorted(root.rglob('*')):
            record(path)
    for kind, destination, source, mode in entries:
        digest.update(str((kind, destination, mode)).encode())
        if kind == 'link':
            digest.update(source.encode())
        elif source is not None and source.exists():
            record(source)
            if source.is_file() and source.is_symlink():
                record(source.resolve())
            elif source.is_dir():
                for path in sorted(source.rglob('*')):
                    record(path)
    return digest.hexdigest()
