"""Package upstream programs and preserve the directory of noninstalled tests."""
import json
import shutil
import sys
from pathlib import Path

build, prefix = map(Path, sys.argv[1:])
info = build / 'meson-info'
programs = prefix / 'libexec/mesa-demos'
commands = prefix / 'bin'
commands.mkdir(parents=True, exist_ok=True)

for target in json.loads((info / 'intro-targets.json').read_text()):
    if target['type'] != 'executable':
        continue
    name = target['name']
    group = Path(target['defined_in']).parent.name
    if target['installed']:
        # X11-only applications require a running Xwayland server.
        native = name.endswith('_wayland') or name in ('eglinfo', 'peglgears', 'vkgears')
        dest = programs / ('native' if native else 'x11') / name
        entry = commands / name
        entry.unlink(missing_ok=True)
        entry.symlink_to(Path('..') / dest.relative_to(prefix))
    else:
        # Upstream has identically named tests in different suites.
        dest = programs / 'tests' / group / name
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(target['filename'][0], dest)

for source, path in json.loads((info / 'intro-installed.json').read_text()).items():
    if path.startswith('/usr/share/mesa-demos/'):
        dest = prefix / Path(path).relative_to('/usr')
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, dest)
