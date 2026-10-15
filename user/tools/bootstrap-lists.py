#!/usr/bin/env python3
"""Print the package and source lists that `mk/userland.mk` has to know.

xbstrap is incremental, but it cannot see the two things that matter here: a
package whose sources live in this repository has no revision to compare
against, and a patch file that changed under an already-patched checkout is
invisible to it. Either would leave a developer editing `drivers/` or
`user/patches/` with a stale binary, so the Makefile decides those two
dependencies itself and drops the affected packages before xbstrap runs.

Deciding which packages those are means knowing the names, and the names are
declared in `user/bootstrap.d`. Keeping a second copy of them in the Makefile
is how the two drift: a package left out of the copy goes on being built from
sources that are not what the tree says they are, and nothing says so. So the
lists are read from the declarations instead, by the small amount of parsing
that takes. The fragments are written by hand in one shape -- `sources:`,
`packages:` and `tasks:` at the left margin, one `  - name:` per entry,
`from_source` and `sources_required` indented under it -- and this script
understands that shape and refuses anything it does not recognise rather than
returning a list that is quietly short.

usage: bootstrap-lists.py (native-packages | port-packages | port-sources)
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BOOTSTRAP = ROOT / "bootstrap.yml"


class ShapeError(Exception):
    """A fragment does not look the way this script knows how to read."""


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
                current = {"section": section, "name": value}
                found.append(current)
                continue
            if current is None:
                raise ShapeError(f"{where}: {stripped!r} belongs to no entry")
            key, _, value = stripped.strip().partition(": ")
            if key in ("from_source", "subdir"):
                current[key] = value
            elif key in ("git", "url"):
                # A source that has to be fetched rather than one that is a
                # directory of this repository; see 10-sources.yml.
                current["fetched"] = True
            elif key == "sources_required":
                if not (value.startswith("[") and value.endswith("]")):
                    raise ShapeError(f"{where}: sources_required is not a list")
                current[key] = [
                    item.strip().strip('"') for item in value[1:-1].split(",") if item.strip()
                ]
    return found


def main(argv):
    if len(argv) != 2:
        sys.stderr.write(__doc__)
        return 2
    what = argv[1]
    everything = entries()
    packages = [entry for entry in everything if entry["section"] == "packages"]
    sources = {entry["name"]: entry for entry in everything if entry["section"] == "sources"}

    def fetched(entry):
        """Whether the source a package is built from has to be fetched.

        A source with a `git` or `url` key is one xbstrap checks out or
        unpacks, and so the one a patch changes; a source that is only a
        `subdir` is a directory of this repository, which has no revision for
        xbstrap to compare against. The two need opposite handling, so they
        are told apart by the key that puts them in one category or the other.
        """
        name = entry.get("from_source")
        if name is None:
            raise ShapeError(f"the package {entry['name']!r} names no source")
        if name not in sources:
            raise ShapeError(f"{entry['name']} is built from the unknown source {name!r}")
        return sources[name].get("fetched", False)

    if what == "native-packages":
        # The packages built by the scripts in `user/tools/build-native.sh`,
        # from directories of this repository.
        names = [entry["name"] for entry in packages if not fetched(entry)]
    elif what == "port-packages":
        names = [entry["name"] for entry in packages if fetched(entry)]
    elif what == "port-sources":
        # Everything a ported package is built out of: the source it comes
        # from and the sources that source needs, which for mlibc is a handful
        names = []
        for entry in packages:
            if not fetched(entry):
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
