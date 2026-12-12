"""Materialize a libalpm local database from the installed image packages."""

from collections import defaultdict
import hashlib
from pathlib import Path
import re
import stat

from package_tree import DISTRO_TARGETS, METADATA_FILES, image_path, read_package_files


# Wine falls back to wineserver synchronization when /dev/ntsync is absent.
LINUX_MODULE_PACKAGES = {'ntsync-autoload'}

ALPM_FIELDS = {
    'pkgbase': 'BASE',
    'pkgdesc': 'DESC',
    'url': 'URL',
    'arch': 'ARCH',
    'builddate': 'BUILDDATE',
    'packager': 'PACKAGER',
    'size': 'SIZE',
    'license': 'LICENSE',
    'group': 'GROUPS',
    'depend': 'DEPENDS',
    'optdepend': 'OPTDEPENDS',
    'provides': 'PROVIDES',
    'conflict': 'CONFLICTS',
    'replaces': 'REPLACES',
}


def archive_metadata(archive):
    members = {Path(member.name).as_posix(): member for member in archive.getmembers()}
    desc = defaultdict(list)
    info = members.get('.PKGINFO')
    if info is not None and info.isfile():
        with archive.extractfile(info) as stream:
            text = stream.read().decode()
        for line in text.splitlines():
            key, _, value = line.partition(' = ')
            if value and key in ALPM_FIELDS:
                desc[ALPM_FIELDS[key]].append(value)
            elif value and key == 'backup':
                member = members.get(value)
                if member is not None and member.isfile():
                    with archive.extractfile(member) as stream:
                        digest = hashlib.file_digest(stream, 'md5').hexdigest()
                    desc['BACKUP'].append(f'{value}\t{digest}')
    metadata = {'desc': dict(desc)}
    script = members.get('.INSTALL')
    if script is not None and script.isfile():
        with archive.extractfile(script) as stream:
            metadata['install'] = stream.read().decode(errors='surrogateescape')
    return metadata


def write_fields(path, fields):
    with path.open('w') as stream:
        for key, values in fields.items():
            if values:
                stream.write(f'%{key}%\n')
                stream.writelines(f'{value}\n' for value in values)
                stream.write('\n')


def native_version(tree):
    if tree.name == 'glibc':
        # Use the compatibility version from the port's installed headers.
        header = (tree / 'usr/include/features.h').read_text()
        major = re.search(r'^#define\s+__GLIBC__\s+(\d+)$', header, re.M)[1]
        minor = re.search(r'^#define\s+__GLIBC_MINOR__\s+(\d+)$', header, re.M)[1]
        return f'{major}.{minor}-1'
    return '0.aether-1'


def configure(root, architecture, protected):
    path = image_path(root, 'etc/pacman.conf', follow_last=True)
    header, options, tail = path.read_text().partition('[options]\n')
    if not options:
        raise ValueError('pacman.conf is missing [options]')
    path.write_text(header + options + 'Include = /etc/pacman.d/aether.conf\n' + tail)
    directory = image_path(root, 'etc/pacman.d', follow_last=True)
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'aether.conf').write_text(
        'DisableSandboxFilesystem\nDisableSandboxSyscalls\n'
        'IgnorePkg = ' + ' '.join(sorted(protected)) + '\n'
    )

    mirror, layout = DISTRO_TARGETS[architecture]
    server = mirror + '/' + layout.format(repo='$repo', arch='$arch')
    mirrorlist = image_path(root, 'etc/pacman.d/mirrorlist', follow_last=True)
    previous = mirrorlist.read_text() if mirrorlist.exists() else ''
    mirrorlist.write_text(f'Server = {server}\n' + previous)


def prepare(root, distro, native_trees, architecture):
    if not image_path(root, 'usr/bin/pacman', follow_last=True).is_file():
        return
    pacman_key = image_path(root, 'usr/bin/pacman-key', follow_last=True)
    if pacman_key.is_file():
        # Have GnuPG finish its current keyring update and exit when the
        # invoking pacman-key shell dies.
        script = pacman_key.read_text()
        original = '\nGPG_PACMAN=(gpg --homedir '
        if original in script:
            pacman_key.write_text(script.replace(
                original, '\nGPG_PACMAN=(setpriv --pdeathsig TERM -- gpg --homedir ', 1))
    records = read_package_files(distro) or {}
    paths = defaultdict(set)
    owners = {}

    def record_paths(name, files):
        for file in files:
            target = image_path(root, file)
            try:
                mode = target.lstat().st_mode
            except FileNotFoundError:
                continue
            path = target.relative_to(root).as_posix()
            if stat.S_ISDIR(mode):
                paths[name].add(path + '/')
            else:
                owners[path] = name

    for name, record in sorted(records.items(), key=lambda item: item[1].get('order', 0)):
        record_paths(name, record['files'])
    protected = set()
    for tree in native_trees:
        name = tree.name
        protected.add(name)
        records[name] = dict(version=native_version(tree), explicit=True,
                             alpm={'desc': {'DESC': ['Aether system package']}})
        record_paths(name, (path.relative_to(tree) for path in tree.rglob('*')
                            if path.parent != tree or path.name not in METADATA_FILES))
    for file, name in owners.items():
        paths[name].add(file)

    database = image_path(root, 'var/lib/pacman/local')
    database.mkdir(parents=True, exist_ok=True)
    (database / 'ALPM_DB_VERSION').write_text('9\n')
    for name, record in sorted(records.items()):
        version = record['version']
        subdirectory = f'{name}-{version}'
        if '/' in subdirectory or any(c.isspace() for c in subdirectory):
            raise ValueError(f'invalid pacman package identity: {subdirectory!r}')
        entry = database / subdirectory
        entry.mkdir()
        metadata = record.get('alpm', {})
        desc = dict(metadata.get('desc', {}))
        if record.get('adapted'):
            protected.add(name)
            desc['DEPENDS'] = [
                dependency for dependency in desc.get('DEPENDS', [])
                if re.split(r'[<>=]', dependency, maxsplit=1)[0]
                not in LINUX_MODULE_PACKAGES
            ]
        backup = [value for value in desc.pop('BACKUP', [])
                  if value.split('\t', 1)[0] in paths[name]]
        desc.update(NAME=[name], VERSION=[version],
                    REASON=['0' if record.get('explicit') else '1'])
        desc.setdefault('ARCH', [architecture])
        write_fields(entry / 'desc', desc)
        write_fields(entry / 'files', {'FILES': sorted(paths[name]), 'BACKUP': backup})
        if 'install' in metadata:
            (entry / 'install').write_text(metadata['install'], errors='surrogateescape')

    # Aether libc and the other native packages are built with the image.
    # BusyBox comes from Debian since Arch packages a static Linux binary.
    protected.update(name for name, record in records.items() if record.get('repo') == 'debian')
    configure(root, architecture, protected)
