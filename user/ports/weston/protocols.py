"""Generate the same Wayland protocol set used by this Weston release."""

import ast
from pathlib import Path
import subprocess
import sys

source, sdk, output = map(Path, sys.argv[1:])
manifest = (source / "protocol/meson.build").read_text()
entries = manifest.split("generated_protocols = ", 1)[1].split("\n]", 1)[0]
scanner = sdk / "libexec/wayland-scanner"
output.mkdir(exist_ok=True)
for name, stage, *version in ast.literal_eval(entries + "\n]"):
    base = name
    if version:
        if stage == "unstable":
            base += "-unstable"
        base += "-" + version[0]
    folder = (source / "protocol" if stage == "internal"
              else sdk / "share/wayland-protocols" / stage / name)
    xml = folder / (base + ".xml")
    for mode in ("private-code", "client-header", "server-header"):
        dest = (base + "-protocol.c" if mode == "private-code" else
                base + "-" + mode.split("-")[0] + "-protocol.h")
        subprocess.run([scanner, mode, xml, output / dest], check=True)
