from pathlib import Path
import re
import subprocess
import sys
import gzip

sdk = Path(sys.argv[1])
protocol = Path("protocol")
protocol.mkdir(exist_ok=True)
manifest = Path("hw/xwayland/meson.build").read_text()
for parts in re.findall(r"^\w+_xml = protodir / (.+)", manifest, re.M):
    xml = sdk.joinpath("share/wayland-protocols", *re.findall("'([^']+)'", parts))
    for mode, suffix in (("client-header", "-client-protocol.h"), ("private-code", "-protocol.c")):
        subprocess.run([sdk / "libexec/wayland-scanner", mode, xml, protocol / (xml.stem + suffix)], check=True)

# Expand libXfont's built-in PCF fonts once when cross-compiling.
def expand(match):
    raw = bytes(int(x, 8) for x in re.findall(r"\\([0-7]{3})", match[2]))
    return match[1] + ",\n".join(str(x) for x in gzip.decompress(raw)) + "\n};"
fonts = Path("fonts/src/builtins/fonts.c")
fonts.write_text(re.sub(r"(static const char file_\w+\[\] = \{)(.*?)\};", expand,
                        fonts.read_text(), flags=re.S))
p = Path("fonts/src/builtins/file.c")
p.write_text(re.sub(r"    if \(\(cooked = BufFilePushZIP.*?    return \(FontFilePtr\) raw;",
                    "    return (FontFilePtr) raw;", p.read_text(), flags=re.S))

units = []
for folder in ("dix", "fb", "mi", "Xi", "xkb", "composite", "damageext", "dbe",
               "miext/damage", "miext/sync", "present", "randr", "record", "render",
               "xfixes", "Xext", "hw/xwayland"):
    text = Path(folder, "meson.build").read_text().split("]", 1)[0]
    units += [folder + "/" + unit for unit in re.findall(r"'([\w-]+\.c)'", text)]
units += ["dix/stubmain.c", "mi/miinitext.c", "Xi/stubs.c", "xkb/ddxKillSrv.c",
          "xkb/ddxPrivate.c", "xkb/ddxVT.c", "Xext/vidmode.c", "Xext/dpms.c", "Xext/saver.c"]
units += ["os/" + name + ".c" for name in
          "WaitFor client backtrace connection inputthread io oscolor osinit ospoll utils xsha1 xprintf log reallocarray strcasestr strlcat strlcpy timingsafe_memcmp".split()]
Path("units").write_text("\n".join(units) + "\n")
