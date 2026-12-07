#!/usr/bin/env python3
"""Install device matches and firmware requirements from Linux modpost."""

import argparse
import json
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("modinfo", type=Path)
parser.add_argument("family")
parser.add_argument("output", type=Path)
parser.add_argument("--bus", required=True)
args = parser.parse_args()
aliases = set()
firmware = set()
family = ("nvidia" if args.family == "nvidia-open" else args.family).encode("ascii")
for record in args.modinfo.read_bytes().split(b"\0"):
    key, _, value = record.partition(b"=")
    module, _, field = key.partition(b".")
    if module != family and not module.startswith(family + b"_"):
        continue
    if field == b"alias" and value.startswith(args.bus.encode("ascii") + b":"):
        aliases.add(value.decode("ascii"))
    elif field == b"firmware":
        firmware.add(value.decode("ascii"))
if not aliases:
    parser.error(f"no device aliases for {args.family}")
with (args.output / "include/lcompat/device-aliases.h").open("w") as header:
    print("static const char *const device_aliases[] = {", file=header)
    for alias in sorted(aliases):
        if "[" in alias:
            parser.error(f"unsupported range in {args.family} alias {alias}")
        print(f"    {json.dumps(alias)},", file=header)
    print("    0,\n};", file=header)
with (args.output / "device-aliases.list").open("w") as manifest:
    for alias in sorted(aliases):
        print(alias, file=manifest)
with (args.output / "firmware.required").open("w") as manifest:
    for name in sorted(firmware):
        print(name, file=manifest)
