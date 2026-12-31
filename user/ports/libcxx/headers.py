"""Generate the C++ view of Aether's C ABI alongside the libc++ SDK."""
import sys
from pathlib import Path

sdk, native = map(Path, sys.argv[1:])
port = sdk / "aether/port"
for header in sorted(port.rglob("*.h")):
    target = native / header.relative_to(port)
    target.parent.mkdir(parents=True, exist_ok=True)
    code = header.read_text().splitlines()
    includes = [s for s in code if s.startswith("#include ")]
    declarations = [s for s in code if not s.startswith(
        ("#include ", "#pragma once", "#define static_assert "))]
    text = "\n".join(declarations).replace("_Noreturn ", "[[noreturn]] ")
    if header.name == "pthread.h":
        includes.remove("#include <aether/lock.h>")
        text = text.replace("_Atomic(pthread_t)", "pthread_t").replace(
            "_Atomic uint32_t", "uint32_t")
        text = ('struct ulock { uint32_t word; };\n'
                '#define ULOCK_INITIALIZER {0}\n' + text)
    if header.name == "wchar.h":
        includes.extend(["#include <time.h>", "#include <stdio.h>"])
    if header.name == "locale.h":
        includes.extend(["#include <time.h>", "#include <string.h>",
                         "#include <ctype.h>", "#include <stdlib.h>"])
    extra = Path(__file__).with_name(header.name)
    if extra.exists():
        text += "\n" + extra.read_text()
    target.write_text("\n".join(["#pragma once", *includes,
                                 'extern "C" {', text, "}", ""]))
for name in ["string.h", "umalloc.h", "format.h"]:
    target = native / "aether" / name
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text('extern "C" {\n#include_next <aether/' + name + '>\n}\n')
