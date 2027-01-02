#!/usr/bin/env python3
"""Read package declarations and track in-tree inputs xbstrap cannot see.

The package and dependency names come from `user/bootstrap.d`, so this script
does not keep a second package list in the Makefile. Per-package signatures
cover each build recipe's in-tree inputs and its declaration. When one changes,
the script clears the package and affected consumers before
xbstrap runs. A changed patch also clears its fetched source so xbstrap applies
the patch to a pristine checkout.

The fragments use one hand-written shape -- `sources:`, `packages:` and
`tasks:` at the left margin, one `  - name:` per entry, and package fields
indented below it. This parser refuses unknown entry shapes instead of
returning a quietly incomplete package graph.

usage: bootstrap-lists.py (native-packages | port-packages | port-sources)
       bootstrap-lists.py source-path NAME
       bootstrap-lists.py invalidate BUILD_ROOT ARCH
"""

import hashlib
import json
import os
import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
REPO_ROOT = ROOT.parent
BOOTSTRAP = ROOT / "bootstrap.yml"


class ShapeError(Exception):
    """A fragment does not look the way this script knows how to read."""


STATE_VERSION = 1
STATE_NAME = ".aether-package-inputs.json"

# These are the source files each `build-native.sh` component compiles or
# copies into its package. Package prerequisites carry changes in its linked
# libraries through the rest of the graph.
NATIVE_COMPONENT_INPUTS = {
    "libsys": ["sys/libsys", "sys/include/aether"],
    "libnative": ["sys/libnative"],
    "libauth": ["user/auth"],
    "libdevice": ["sys/libdevice"],
    "libdriver": ["sys/libdriver"],
    "ambus": ["ambus"],
    "bus": ["drivers/bus"],
    "init": ["user/init"],
    "dtb": ["drivers/dtb"],
    "libcdev": ["drivers/libcdev"],
    "liblcompat": ["drivers/lcompat"],
    "lcompat-driver": [],
    "ramfs": ["drivers/ramfs"],
    "tty": ["drivers/tty"],
    "console": ["drivers/console"],
    "libvirtio": ["drivers/virtio"],
    "libdrmdrv": ["drivers/gpu/libdrmdrv"],
    "libsnd": ["drivers/sound/libsnd"],
    "libusb": ["drivers/usb/libusb", "drivers/usb/include/aether"],
    "virtio-blk": ["drivers/block/virtio-blk",
                   "drivers/block/blockserver/device.h"],
    "blockserver": ["drivers/block/blockserver", "drivers/block/usb-msc"],
    "ext2": ["drivers/block/ext2", "drivers/block/libblockfs"],
    "virtio-net": ["drivers/net/virtio-net",
                   "drivers/net/netserver/device.h"],
    "virtio-sound": ["drivers/sound/virtio-sound", "drivers/sound/libsnd"],
    "netserver": ["drivers/net/netserver", "drivers/net/usb-rndis"],
    "virtio-gpu": ["drivers/gpu/virtio-gpu",
                   "drivers/gpu/display/device.h"],
    "simple": ["drivers/gpu/display", "drivers/gpu/simple",
               "drivers/gpu/virtio-gpu/device.h"],
    "display": ["drivers/gpu/display", "drivers/gpu/simple/device.h"],
    "fbcon": ["drivers/fbcon"],
    "ps2": ["drivers/input/ps2"],
    "usbhid": ["drivers/input/usbhid"],
    "xhci": ["drivers/usb/controllers/xhci"],
    "liblwip": ["drivers/net/lwip"],
}

def list_value(value):
    """Read the inline quoted lists used for package dependencies and args."""
    if not (value.startswith("[") and value.endswith("]")):
        raise ShapeError(f"expected an inline list, got {value!r}")
    return [
        double or single
        for double, single in re.findall(r'''(?:"([^"]*)"|'([^']*)')''', value)
    ]


def fragment_paths():
    """The fragments `bootstrap.yml` imports, in the order it names them."""
    text = BOOTSTRAP.read_text()
    names = re.findall(r"^  - file: (\S+)$", text, re.MULTILINE)
    if not names:
        raise ShapeError(f"{BOOTSTRAP} names no fragments to import")
    return [ROOT / name for name in names]


def entries():
    """Every package and source the fragments declare, as dictionaries.

    Each entry carries at least `section` and `name`; a package may also carry
    `from_source` and `sources_required`.
    """
    found = []
    for path in fragment_paths():
        section = None
        current = None
        for number, line in enumerate(path.read_text().splitlines(), 1):
            stripped = line.split("#", 1)[0].rstrip()
            if not stripped:
                continue
            where = f"{path.name}:{number}"
            if not line[:1].isspace():
                if not stripped.endswith(":"):
                    raise ShapeError(f"{where}: expected a section, got {stripped!r}")
                section = stripped[:-1]
                current = None
                continue
            if section not in ("sources", "packages"):
                continue
            if stripped.startswith("  - "):
                key, _, value = stripped[4:].partition(": ")
                if key != "name":
                    raise ShapeError(f"{where}: an entry starts with {key!r}")
                current = {"section": section, "name": value,
                           "config": [stripped.strip()]}
                found.append(current)
                continue
            if current is None:
                raise ShapeError(f"{where}: {stripped!r} belongs to no entry")
            current["config"].append(stripped.strip())
            key, _, value = stripped.strip().partition(": ")
            if key in ("from_source", "subdir"):
                current[key] = value
            elif key == "labels":
                current[key] = set(re.findall(r"[\w-]+", value))
            elif key in ("git", "url"):
                # A source that has to be fetched rather than one that is a
                # directory of this repository; see 10-sources.yml.
                current["fetched"] = True
            elif key in ("sources_required", "pkgs_required", "args"):
                try:
                    current[key] = list_value(value)
                except ShapeError as error:
                    raise ShapeError(f"{where}: {error}") from error
    return found


def fetched(entry, sources):
    """Whether an entry's source is managed by xbstrap as an upstream tree."""
    name = entry.get("from_source")
    if name is None:
        raise ShapeError(f"the package {entry['name']!r} names no source")
    if name not in sources:
        raise ShapeError(f"{entry['name']} is built from the unknown source {name!r}")
    return sources[name].get("fetched", False)


def source_path(source):
    return ROOT / source.get("subdir", "") / source["name"]


def input_paths(package, arch):
    """The in-tree files a package's build recipe reads directly."""
    args = package.get("args", [])
    if not args:
        raise ShapeError(f"the package {package['name']!r} has no build command")
    script = Path(args[0]).name
    paths = [ROOT / "tools" / script]

    if script in ("build-native.sh", "build-nvidia-firmware.sh", "build-linux-headers.sh"):
        paths.append(ROOT / "tools" / "toolchain.sh")

    if script == "build-native.sh":
        if len(args) < 2 or args[1] not in NATIVE_COMPONENT_INPUTS:
            raise ShapeError(f"{package['name']} has an unknown native build target")
        paths.extend(REPO_ROOT / path
                     for path in NATIVE_COMPONENT_INPUTS[args[1]])
        if args[1] == "lcompat-driver":
            paths.append(REPO_ROOT / "drivers" / args[2])
        if args[1] == "libdriver":
            paths.append(REPO_ROOT / "sys/libdriver/include/aether")
        if args[1] not in ("libsys", "libnative", "libdriver", "libdevice",
                           "libvirtio", "libdrmdrv", "libsnd", "libusb", "liblwip", "liblcompat"):
            paths.extend((REPO_ROOT / "sys/libsys/arch" / arch / "start.S",
                          REPO_ROOT / "user/arch" / arch / "program.ld"))
    elif script == "build-libport.sh":
        paths.extend((ROOT / "tools/toolchain.sh", ROOT / "ports/native-net",
                      REPO_ROOT / "sys/libport",
                      REPO_ROOT / "sys/libsys/arch" / arch / "start.S"))
    elif script == "build-gnu.sh":
        paths.extend((ROOT / "tools/toolchain.sh", ROOT / "ports" / "gnu",
                      ROOT / "ports" / "gcc"))
    elif script == "build-java-media.sh":
        paths.extend((ROOT / "tools/toolchain.sh", ROOT / "ports" / args[1],
                      ROOT / "ports/native-media", ROOT / "ports/pipewire/pcm.h"))
    elif script == "build-java.sh":
        paths.extend((ROOT / "tools/toolchain.sh", ROOT / "ports" / args[1]))
        if args[1] == "openjdk25":
            paths.extend((ROOT / "ports/musl/math.sh", ROOT / "ports/native-net",
                          REPO_ROOT / "sys/libport/scan.h",
                          REPO_ROOT / "sys/libsys/arch" / arch / "start.S"))
        elif args[1] in ("lwjgl", "jna"):
            paths.append(ROOT / "ports/libffi")
    elif script == "build-native-port.sh":
        paths.extend((ROOT / "tools/toolchain.sh", ROOT / "ports" / args[1],
                      REPO_ROOT / "sys/libsys/arch" / arch / "start.S"))
        if args[1] in ("nginx", "apachebench"):
            paths.append(ROOT / "ports/native-net")
    elif script in ("build-port.sh", "build-media.sh"):
        paths.extend((ROOT / "tools/toolchain.sh", ROOT / "ports" / args[1]))
        if script == "build-media.sh" and args[1] in ("acl", "curl", "libarchive", "xz"):
            paths.append(ROOT / "ports/autotools.sh")
        if script == "build-media.sh" and args[1] in ("glib", "mesa", "mesa-venus", "mesa-demos",
                                                       "cairo", "fontconfig", "freetype", "fribidi",
                                                       "gdk-pixbuf", "harfbuzz", "pango", "wayland",
                                                       "wayland-protocols", "xkbcommon", "libpng", "libxml2",
                                                       "libdrm", "expat", "dbus", "libffi"):
            paths.append(ROOT / "tools/meson-media.sh")
        if args[1] == "sdl3":
            paths.extend((ROOT / "ports/native-media", ROOT / "ports/pipewire/pcm.h"))
        if args[1] == "busybox":
            paths.extend((ROOT / "tools/build-native.sh",
                          ROOT / "ports/musl/ctype.h",
                          REPO_ROOT / "sys/libsys/arch" / arch / "start.S"))
        if args[1] in ("glib", "mesa", "mesa-venus", "mesa-demos"):
            paths.extend((ROOT / "tools/meson-media.sh",
                          ROOT / "tools/meson-compiler.sh"))
        if args[1] == "mesa-venus":
            paths.append(ROOT / "ports/mesa/native.patch")
    elif script == "build-lcompat-runtime.sh":
        port = REPO_ROOT / "drivers" / args[1]
        paths.extend((REPO_ROOT / "drivers/lcompat/lkl", REPO_ROOT / "drivers/libcdev/include", port / "configure.sh",
                      port / "adapters.list", ROOT / "tools/toolchain.sh"))
        for adapter in (port / "adapters.list").read_text().splitlines():
            if (port / (adapter + ".c")).exists():
                paths.extend((port / (adapter + ".c"), port / (adapter + ".h")))
        if (port / "kernel.sh").exists():
            paths.append(port / "kernel.sh")
        if (port / "linux").is_dir():
            paths.append(port / "linux")
        if (port / "lkl.patch").exists():
            paths.append(port / "lkl.patch")
    elif script == "build-lcompat-driver.sh":
        paths.extend((REPO_ROOT / "drivers" / args[1] / "main.c",
                      REPO_ROOT / "sys/libsys/arch" / arch / "start.S",
                      ROOT / "arch" / arch / "program.ld",
                      ROOT / "tools/toolchain.sh"))
    source_names = [package.get("from_source")]
    source_names.extend(package.get("sources_required", []))
    for source_name in source_names:
        if source_name:
            paths.append(ROOT / "patches" / source_name)
    return paths


def path_digest(paths, arch=None):
    """Hash source paths, including additions, removals, modes and symlinks."""
    digest = hashlib.sha256()
    files = set()
    for path in paths:
        if path.is_dir() and not path.is_symlink():
            for item in path.rglob("*"):
                relative = item.relative_to(path)
                if arch is not None and "arch" in relative.parts:
                    index = relative.parts.index("arch")
                    if (index + 1 < len(relative.parts) and
                            relative.parts[index + 1] != arch and
                            not (arch.startswith("riscv") and relative.parts[index + 1] == "riscv")):
                        continue
                if (item.name != ".xbstrap" and not item.name.endswith(".xbstrap")
                        and (item.is_file() or item.is_symlink())):
                    files.add(item)
        else:
            files.add(path)
    for path in sorted(files):
        relative = path.relative_to(REPO_ROOT).as_posix()
        digest.update(relative.encode())
        if not path.exists() and not path.is_symlink():
            digest.update(b"missing")
            continue
        info = path.lstat()
        digest.update(str(info.st_mode).encode())
        if path.is_symlink():
            digest.update(os.readlink(path).encode())
        if path.is_file():
            with path.open("rb") as source:
                for block in iter(lambda: source.read(1024 * 1024), b""):
                    digest.update(block)
    return digest.hexdigest()


def package_state(arch):
    """Current package inputs and fetched-source patch signatures."""
    everything = entries()
    packages = [entry for entry in everything if entry["section"] == "packages"]
    sources = {entry["name"]: entry for entry in everything
               if entry["section"] == "sources"}

    signatures = {}
    source_patches = {}
    for package in packages:
        if fetched(package, sources):
            source_names = [package["from_source"]]
            source_names.extend(package.get("sources_required", []))
            for source_name in source_names:
                source = sources.get(source_name)
                if source is None:
                    raise ShapeError(
                        f"{package['name']} names the unknown source {source_name!r}"
                    )
                if source.get("fetched"):
                    source_patches[source_name] = path_digest(
                        [ROOT / "patches" / source_name]
                    )
        details = json.dumps({
            "name": package["name"],
            "source": package.get("from_source"),
            "dependencies": package.get("pkgs_required", []),
            "args": package.get("args", []),
            "declaration": package["config"],
            "sources": [sources[name]["config"] for name in
                        [package.get("from_source"),
                         *package.get("sources_required", [])]
                        if name in sources],
        }, sort_keys=True).encode()
        signatures[package["name"]] = hashlib.sha256(
            details +
            bytes.fromhex(path_digest(input_paths(package, arch), arch))
        ).hexdigest()
    return packages, sources, signatures, source_patches


def state_path(build_root):
    return build_root / STATE_NAME


def read_state(build_root):
    try:
        state = json.loads(state_path(build_root).read_text())
    except (OSError, json.JSONDecodeError):
        return {}
    if (state.get("version") != STATE_VERSION or
            not isinstance(state.get("packages"), dict) or
            not state["packages"]):
        return {}
    return state


def drop_package(build_root, name):
    if "/" in name or name in (".", ".."):
        raise ShapeError(f"invalid package name: {name!r}")
    # xbstrap overlays a new package on the old sysroot. Retired SDK
    # headers must not shadow the headers supplied by a different package.
    includes = Path("usr/include")
    package = build_root / "packages" / name
    for source in (package / includes).rglob("*"):
        if not source.is_file():
            continue
        installed = build_root / "sysroot" / source.relative_to(package)
        if installed.is_file() and (installed.samefile(source) or
                                    installed.read_bytes() == source.read_bytes()):
            installed.unlink()
    for path in (build_root / "packages" / name,
                 build_root / "pkg-builds" / name,
                 build_root / "sysroot/etc/xbstrap" / f"{name}.installed"):
        if path.is_dir() and not path.is_symlink():
            shutil.rmtree(path)
        elif path.exists() or path.is_symlink():
            path.unlink()


# These packages publish a versioned shared library. Changes to private
# implementation files leave existing PIE clients usable. Entry objects go
# into the executable and therefore count as part of the public interface.
SHARED_INPUTS = {
    "aether-libsys": ["sys/include/aether", "sys/libsys/arch/{arch}/start.S"],
    "aether-libnative": ["sys/libnative/include"],
    "aether-libdevice": ["sys/libdevice/include"],
    "aether-libdriver": ["sys/libdriver/include"],
    "aether-libusb": ["drivers/usb/include"],
    "aether-libvirtio": ["drivers/virtio/transport.h"],
    "aether-libport": ["sys/libport/include", "sys/libport/entry.c",
                       "sys/libsys/arch/{arch}/start.S"],
}


def interface_signatures(arch):
    return {name: path_digest([REPO_ROOT / path.format(arch=arch) for path in paths], arch)
            for name, paths in SHARED_INPUTS.items()}


def affected_packages(packages, changed, private=frozenset()):
    """Changed packages and every package that depends on one of them."""
    dependents = {package["name"]: set() for package in packages}
    for package in packages:
        for dependency in package.get("pkgs_required", []):
            if dependency in dependents:
                dependents[dependency].add(package["name"])
    # Only static executables need relinking on a private library change.
    affected = changed - private
    for package in packages:
        args = package.get("args", [])
        if not args:
            continue
        script = Path(args[0]).name
        if script == "build-native.sh" and args[1] == "init":
            static = {"aether-libsys", "aether-libnative", "aether-libdevice"}
        elif script == "build-lcompat-driver.sh":
            static = {"aether-libsys", "aether-libnative", "aether-libdevice",
                      "aether-libdriver"}
            if "-lusb" in args:
                static.add("aether-libusb")
        else:
            continue
        if static & private:
            affected.add(package["name"])
    pending = list(affected)
    while pending:
        for dependent in dependents.get(pending.pop(), ()):
            if dependent not in affected:
                affected.add(dependent)
                pending.append(dependent)
    return affected | private


def invalidate(build_root, arch):
    packages, sources, signatures, source_patches = package_state(arch)
    # Mutually exclusive variants can install the same soname. Reinstall a
    # cached variant after a configuration switch, even if it didn't change.
    site = build_root / "bootstrap-site.yml"
    if site.is_file():
        ban = re.search(r"^  ban: \[([^\]]*)\]", site.read_text(), re.MULTILINE)
        banned = set(re.findall(r"[\w-]+", ban[1])) if ban else set()
        for package in packages:
            if package.get("labels", set()) & banned:
                marker = build_root / "sysroot/etc/xbstrap" / (package["name"] + ".installed")
                marker.unlink(missing_ok=True)
    previous = read_state(build_root)
    old_signatures = previous.get("packages", {})
    changed = ({name for name, signature in signatures.items()
                if name in old_signatures and old_signatures[name] != signature}
               if previous else {package["name"] for package in packages})
    removed = set(old_signatures) - set(signatures)
    for source_name, signature in source_patches.items():
        if (source_name in previous.get("source_patches", {}) and
                previous["source_patches"][source_name] != signature and
                sources[source_name].get("fetched")):
            source_dir = source_path(sources[source_name])
            if source_dir.is_dir():
                shutil.rmtree(source_dir)
    interfaces = interface_signatures(arch)
    private = {name for name in changed & interfaces.keys()
               if previous.get("interfaces", {}).get(name) == interfaces[name]}
    affected = affected_packages(packages, changed, private)
    for name in sorted(affected | removed):
        drop_package(build_root, name)
    if affected or removed:
        names = sorted(affected | removed)
        print("user: rebuilding affected packages: " + ", ".join(names))
    # Record which inputs have already been invalidated. xbstrap's staging
    # directories and installed markers track which steps still need to run
    # if the build fails or is interrupted.
    state = {"version": STATE_VERSION, "packages": signatures,
             "source_patches": source_patches, "interfaces": interfaces}
    if state == previous:
        return
    destination = state_path(build_root)
    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary = destination.with_suffix(destination.suffix + ".tmp")
    temporary.write_text(json.dumps(state, sort_keys=True) + "\n")
    os.replace(temporary, destination)


def main(argv):
    if len(argv) == 4 and argv[1] == "invalidate":
        invalidate(Path(argv[2]).resolve(), argv[3])
        return 0
    if len(argv) == 3 and argv[1] == "source-path":
        for source in entries():
            if source["section"] == "sources" and source["name"] == argv[2]:
                print(source_path(source))
                return 0
        raise ShapeError(f"unknown source {argv[2]}")
    if len(argv) != 2:
        sys.stderr.write(__doc__)
        return 2
    what = argv[1]
    everything = entries()
    packages = [entry for entry in everything if entry["section"] == "packages"]
    sources = {entry["name"]: entry for entry in everything if entry["section"] == "sources"}

    if what == "native-packages":
        # The packages built by the scripts in `user/tools/build-native.sh`,
        # from directories of this repository.
        names = [entry["name"] for entry in packages if not fetched(entry, sources)]
    elif what == "port-packages":
        names = [entry["name"] for entry in packages if fetched(entry, sources)]
    elif what == "port-sources":
        # Everything a ported package is built out of: the source it comes
        # from and the sources that source needs, declared by the package.
        names = []
        for entry in packages:
            if not fetched(entry, sources):
                continue
            required = [entry["from_source"]] + entry.get("sources_required", [])
            for name in required:
                if name not in sources:
                    raise ShapeError(f"{entry['name']} names the unknown source {name!r}")
                if name not in names:
                    names.append(name)
    else:
        sys.stderr.write(__doc__)
        return 2
    if not names:
        raise ShapeError(f"the fragments declare no {what}")
    print(" ".join(names))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except ShapeError as error:
        sys.stderr.write(f"bootstrap-lists.py: {error}\n")
        sys.exit(1)
