"""Merge installed package trees without resolving guest links on the host."""

from collections import deque
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat

OWNERSHIP_FILE = '.distro-ownership.json'
PACKAGE_FILES = '.distro-files.json'
METADATA_FILES = {OWNERSHIP_FILE, PACKAGE_FILES, '.distro-packages'}

# The package reader and the installed package manager use the same mirrors.
DISTRO_TARGETS = {
    "x86_64": ("https://mirrors.ustc.edu.cn/archlinux", "{repo}/os/{arch}"),
    "riscv64": ("https://mirror.iscas.ac.cn/archriscv/repo", "{repo}"),
    "aarch64": ("https://mirrors.ustc.edu.cn/archlinuxarm", "{arch}/{repo}"),
}


def read_package_files(root):
    """Read package file ownership, or report that the tree is legacy."""
    path = root / PACKAGE_FILES
    if not path.exists():
        return None
    records = json.loads(path.read_text())
    if not isinstance(records, dict):
        raise ValueError(f'invalid package file metadata: {path}')
    for name, record in records.items():
        if (not name or not isinstance(record, dict) or
                not isinstance(record.get('version'), str) or
                not isinstance(record.get('files'), list) or
                any(not isinstance(item, str) or not item or
                    Path(item).is_absolute() or item in METADATA_FILES or
                    '..' in Path(item).parts for item in record['files'])):
            raise ValueError(f'invalid package file metadata: {name!r}')
    return records


def read_ownership(root):
    """Guest ownership is archive metadata, never the build host's identity."""
    path = root / OWNERSHIP_FILE
    if not path.exists():
        return {}
    records = json.loads(path.read_text())
    if not isinstance(records, dict):
        raise ValueError(f'invalid package ownership: {path}')
    for name, ids in records.items():
        if (not name or Path(name).is_absolute() or '..' in Path(name).parts or
                not isinstance(ids, list) or len(ids) != 2 or
                any(type(value) is not int or not 0 <= value <= 0xFFFFFFFF for value in ids)):
            raise ValueError(f'invalid package ownership record: {name!r}')
    return records


def write_ownership(root, records):
    (root / OWNERSHIP_FILE).write_text(json.dumps(records, sort_keys=True) + '\n')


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


def merge_tree(source, root, destination=Path('.'), ownership=None,
               source_root=None, source_ownership=None):
    if source_root is None:
        source_root = source
        source_ownership = read_ownership(source) if ownership is not None else {}

    def record(entry, target):
        if ownership is not None:
            ids = source_ownership.get(entry.relative_to(source_root).as_posix(), (0, 0))
            ownership[target] = ids

    target = image_path(root, destination, follow_last=True)
    if target.exists() and not target.is_dir():
        target.unlink()
    target.mkdir(parents=True, exist_ok=True)
    record(source, target)
    for entry in sorted(source.iterdir()):
        if entry.parent == source_root and entry.name in METADATA_FILES:
            continue
        name = destination / entry.name
        mode = entry.lstat().st_mode
        if stat.S_ISDIR(mode):
            merge_tree(entry, root, name, ownership, source_root, source_ownership)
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
                shutil.copyfile(entry, target)
            except PermissionError:
                entry.chmod(stat.S_IMODE(mode) | stat.S_IRUSR)
                try:
                    shutil.copyfile(entry, target)
                finally:
                    entry.chmod(stat.S_IMODE(mode))
            shutil.copystat(entry, target)
        else:
            raise ValueError(f'unsupported package file: {entry}')
        record(entry, target)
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
