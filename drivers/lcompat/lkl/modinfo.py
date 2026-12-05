#!/usr/bin/env python3
"""Install device matches and firmware requirements from Linux modpost."""

import argparse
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
with (args.output / f"75-{args.family}.rules").open("w") as rules:
    for alias in sorted(aliases):
        bus = alias.split(":", 1)[0]
        print(f'SUBSYSTEM=="{bus}", ENV{{MODALIAS}}=="{alias}", ENV{{AETHER_DRIVER}}="{args.family}"', file=rules)
with (args.output / "firmware.required").open("w") as manifest:
    for name in sorted(firmware):
        print(name, file=manifest)
