import argparse
import re
import subprocess
import sys
from pathlib import Path

ext2_SUSPECT = ("wrong", "Fix?", "WARNING", "corrupt", "invalid", "error")


def ext2_pattern(size):
    return bytes((offset * 29 + 7 & 255 for offset in range(size)))


def ext2_main(argv):
    parser = argparse.ArgumentParser(
        description="Check an ext2 image left behind by the write test"
    )
    parser.add_argument("image", type=Path)
    parser.add_argument(
        "--pattern-file",
        nargs=2,
        metavar=("PATH", "SIZE"),
        help="require PATH to hold SIZE bytes of the disk check's pattern",
    )
    options = parser.parse_args(argv)
    if not options.image.exists():
        print(f"{options.image}: no such image", file=sys.stderr)
        return 1
    check = subprocess.run(
        ["e2fsck", "-fn", str(options.image)], capture_output=True, text=True
    )
    output = check.stdout + check.stderr
    print(output, end="")
    bad = [
        line
        for line in output.splitlines()
        if any((word in line for word in ext2_SUSPECT))
    ]
    listing = subprocess.run(
        ["debugfs", "-R", "ls -l /", str(options.image)], capture_output=True, text=True
    )
    print(listing.stdout, end="")
    if check.returncode != 0:
        print(f"e2fsck failed with status {check.returncode}", file=sys.stderr)
        return 1
    if bad:
        print("e2fsck reported a problem:", file=sys.stderr)
        for line in bad:
            print(f"  {line}", file=sys.stderr)
        return 1
    if options.pattern_file is not None:
        path, size = options.pattern_file
        expect = ext2_pattern(int(size))
        found = subprocess.run(
            ["debugfs", "-R", f"cat {path}", str(options.image)], capture_output=True
        )
        print(f"debugfs cat {path}: {len(found.stdout)} bytes, expected {len(expect)}")
        if found.returncode != 0 or found.stdout != expect:
            print(
                f"{path} is not the file the disk check should have written",
                file=sys.stderr,
            )
            if found.stderr:
                print(found.stderr.decode(errors="replace"), file=sys.stderr)
            return 1
    return 0


display_COLUMN_STRIDE = 37
display_ROW_STRIDE = 29
display_MINIMUM_DISTINCT = 64
display_FALLBACK_CONSOLE = (720, 400)


def read_ppm(path):
    with path.open("rb") as reader:
        if reader.readline().strip() != b"P6":
            print(f"{path}: not a binary PPM", file=sys.stderr)
            return None
        try:
            width, height = (int(value) for value in reader.readline().split())
            maximum = int(reader.readline())
        except ValueError:
            print(f"{path}: malformed PPM header", file=sys.stderr)
            return None
        if maximum != 255:
            print(f"{path}: {maximum} is not the maximum this reads", file=sys.stderr)
            return None
        body = reader.read()
    expected = width * height * 3
    if len(body) != expected:
        print(
            f"{path}: {len(body)} bytes of pixels, {expected} expected", file=sys.stderr
        )
        return None
    return (width, height, body)


def display_drawn(column, row, width, height):
    return (
        column * 255 // (width - 1),
        row * 255 // (height - 1),
        (column ^ row) & 255,
    )


def display_sample_points(width, height):
    points = {
        (0, 0),
        (width - 1, 0),
        (0, height - 1),
        (width - 1, height - 1),
        (width // 2, height // 2),
        (1, 1),
        (width // 3, height // 3),
    }
    for row in range(0, height, display_ROW_STRIDE):
        for column in range(0, width, display_COLUMN_STRIDE):
            points.add((column, row))
    return sorted(points)


def display_main(argv):
    parser = argparse.ArgumentParser(
        description="Check a screendump of the display check's guest"
    )
    parser.add_argument("screendump", type=Path, help="the picture the runner captured")
    parser.add_argument(
        "--log", type=Path, help="the log the guest's output was written to"
    )
    options = parser.parse_args(argv)
    if not options.screendump.exists():
        print(
            f"{options.screendump}: no such file -- the runner was not asked for a picture, or QEMU would not give one",
            file=sys.stderr,
        )
        return 1
    picture = read_ppm(options.screendump)
    if picture is None:
        return 1
    width, height, body = picture
    print(f"{options.screendump}: {width}x{height}")
    if (width, height) == display_FALLBACK_CONSOLE:
        print(
            "this is QEMU's own console, not the guest's scanout: the guest never took the display over, or the device it drives is not the machine's primary one (see QEMU_DISPLAY_FLAGS)",
            file=sys.stderr,
        )
        return 1
    mismatches = []
    colours = set()
    for column, row in display_sample_points(width, height):
        offset = (row * width + column) * 3
        got = (body[offset], body[offset + 1], body[offset + 2])
        want = display_drawn(column, row, width, height)
        colours.add(got)
        if got != want:
            mismatches.append((column, row, got, want))
    print(
        f"sampled {len(display_sample_points(width, height))} pixels, {len(colours)} distinct colours, {len(mismatches)} disagree"
    )
    if mismatches:
        print(
            f"the picture on the screen is not the one the guest drew; the first {min(len(mismatches), 8)} of {len(mismatches)}:",
            file=sys.stderr,
        )
        for column, row, got, want in mismatches[:8]:
            print(
                f"  ({column},{row}): {got} on the screen, {want} drawn",
                file=sys.stderr,
            )
        return 1
    if len(colours) < display_MINIMUM_DISTINCT:
        print(
            f"every sample agrees, but there are only {len(colours)} distinct colours on the surface and the pattern has far more: the picture is flat where it should vary",
            file=sys.stderr,
        )
        return 1
    print("display: the pixels the guest drew are the pixels on the screen")
    return 0


fbcon_BACKGROUND = (0, 0, 0)
fbcon_FOREGROUND = (208, 208, 208)
fbcon_CELL = 8
fbcon_GLYPH_WIDTH = 5
fbcon_GLYPH = re.compile(
    "^\\s*((?:0x[0-9a-fA-F]{2}\\s*,\\s*){7}0x[0-9a-fA-F]{2}\\s*,?)\\s*/\\*\\s*(.*?)\\s*\\*/"
)
fbcon_GLYPH_TOLERANCE = 0.05
fbcon_MINIMUM_LETTERS = 200
fbcon_MINIMUM_DISTINCT = 20


def fbcon_read_font(path):
    glyphs = {}
    order = []
    for line in path.read_text().splitlines():
        match = fbcon_GLYPH.match(line)
        if match is None:
            continue
        values = [
            int(value, 16) for value in match.group(1).split(",") if value.strip()
        ]
        character = match.group(2)
        glyphs[character] = values
        order.append(character)
    return (glyphs, order)


def fbcon_cell_bitmap(body, width, column, row):
    rows = []
    blank = True
    for line in range(fbcon_CELL):
        value = 0
        for pixel in range(fbcon_CELL):
            offset = (
                (row * fbcon_CELL + line) * width + (column * fbcon_CELL + pixel)
            ) * 3
            colour = (body[offset], body[offset + 1], body[offset + 2])
            if colour == fbcon_FOREGROUND:
                if pixel < fbcon_GLYPH_WIDTH:
                    value |= 1 << fbcon_GLYPH_WIDTH - 1 - pixel
                blank = False
            elif colour != fbcon_BACKGROUND:
                value |= 224
                blank = False
        rows.append(value)
    return None if blank else rows


def fbcon_read_screen(width, height, body, glyphs):
    by_bitmap = {}
    for character, rows in glyphs.items():
        by_bitmap.setdefault(tuple(rows), character)
    lines = []
    matched = 0
    unmatched = 0
    distinct = set()
    for row in range(height // fbcon_CELL):
        text = []
        for column in range(width // fbcon_CELL):
            bitmap = fbcon_cell_bitmap(body, width, column, row)
            if bitmap is None:
                text.append(" ")
                continue
            character = by_bitmap.get(tuple(bitmap))
            if character is None:
                unmatched += 1
                text.append("?")
            else:
                matched += 1
                if character != " ":
                    distinct.add(character)
                text.append(character)
        lines.append("".join(text).rstrip())
    return (lines, matched, unmatched, distinct)


def fbcon_main(argv):
    parser = argparse.ArgumentParser(
        description="Check that the guest's console put the log on the screen"
    )
    parser.add_argument(
        "screendump", type=Path, help="the picture the runner took (tools/qemu.py)"
    )
    parser.add_argument(
        "--font",
        type=Path,
        default=Path(__file__).resolve().parents[1] / "drivers/fbcon/font.h",
        help="the console's font, which the picture is read with",
    )
    parser.add_argument("--text", action="append", default=[], help="text required in the captured frame")
    parser.add_argument("--forbid", action="append", default=[], help="text forbidden in the captured frame")
    options = parser.parse_args(argv)
    for path in (options.screendump, options.font):
        if not path.exists():
            print(f"{path}: no such file", file=sys.stderr)
            return 1
    glyphs, _ = fbcon_read_font(options.font)
    if len(glyphs) < 96:
        print(
            f"{options.font}: only {len(glyphs)} glyphs were read out of it",
            file=sys.stderr,
        )
        return 1
    print(f"{options.font}: {len(glyphs)} glyphs")
    picture = read_ppm(options.screendump)
    if picture is None:
        return 1
    width, height, body = picture
    print(f"{options.screendump}: {width}x{height}")
    if width % fbcon_CELL != 0 or height % fbcon_CELL != 0:
        print(
            f"the screen is not a whole number of {fbcon_CELL}-pixel cells; the console draws on a grid of them and sizes its buffer to it",
            file=sys.stderr,
        )
        return 1
    lines, matched, unmatched, distinct = fbcon_read_screen(width, height, body, glyphs)
    cells = matched + unmatched
    print(
        f"{cells} cells, {matched} letters, {unmatched} not letters, {len(distinct)} distinct letters"
    )
    for line in lines:
        if line:
            print(f"  |{line}|")
    if matched + unmatched == 0:
        print("the screen is blank: nothing was drawn on it", file=sys.stderr)
        return 1
    if unmatched > cells * fbcon_GLYPH_TOLERANCE:
        print(
            f"{unmatched} of {cells} cells hold something that is neither blank nor one of the console's letters, which is more than a screen being redrawn can account for",
            file=sys.stderr,
        )
        return 1
    if matched < fbcon_MINIMUM_LETTERS:
        print(
            f"only {matched} cells hold a letter, and a screen with the log on it holds far more",
            file=sys.stderr,
        )
        return 1
    if len(distinct) < fbcon_MINIMUM_DISTINCT:
        print(
            f"the letters that are there are only {sorted(distinct)}, and text of any length uses more than that",
            file=sys.stderr,
        )
        return 1
    for text in options.forbid:
        if any(text in line for line in lines):
            print(f"unexpected {text!r} in the framebuffer", file=sys.stderr)
            return 1
    for text in options.text:
        if not any(text in line for line in lines):
            print(f"expected {text!r} in the framebuffer", file=sys.stderr)
            return 1
    print("fbcon: the letters on the screen are the ones the console drew")
    return 0


drm_COLUMN_STRIDE = 37
drm_ROW_STRIDE = 29
drm_MINIMUM_DISTINCT = 64
drm_FALLBACK_CONSOLE = (720, 400)


def drm_flipped(column, row, width, height):
    return (255 - column * 255 // (width - 1), 255 - row * 255 // (height - 1), 192)


def drm_not_flipped(column, row, width, height):
    return (column * 255 // (width - 1), row * 255 // (height - 1), 32)


def drm_sample_points(width, height):
    points = {
        (0, 0),
        (width - 1, 0),
        (0, height - 1),
        (width - 1, height - 1),
        (width // 2, height // 2),
        (1, 1),
        (width // 3, height // 3),
    }
    for row in range(0, height, drm_ROW_STRIDE):
        for column in range(0, width, drm_COLUMN_STRIDE):
            points.add((column, row))
    return sorted(points)


def xwayland_main(argv):
    parser = argparse.ArgumentParser(description="Check X11 pixels on Weston scanout")
    parser.add_argument("screendump", type=Path)
    picture = read_ppm(parser.parse_args(argv).screendump)
    if not picture:
        return 1
    width, height, pixels = picture
    # The WM chooses the position and scale. Check for a two-colour rectangle
    # with the same horizontal ordering over many independent scanlines.
    colors = (bytes.fromhex("159c87"), bytes.fromhex("e05236"))
    rows = 0
    for y in range(height):
        row = pixels[3 * y * width:3 * (y + 1) * width]
        a, b = (row.find(rgb * max(1, width // 16)) for rgb in colors)
        if 0 <= a < b:
            rows += 1
    if rows < height // 8:
        print(f"Xwayland rectangle found on only {rows} of {height} scanlines")
        return 1
    print(f"Weston displayed X11 pixels on {rows} scanlines at {width}x{height}")
    return 0


def weston_main(argv):
    parser = argparse.ArgumentParser(description="Check the Weston SHM client scanout")
    parser.add_argument("screendump", type=Path)
    picture = read_ppm(parser.parse_args(argv).screendump)
    if not picture:
        return 1
    width, height, pixels = picture
    colors = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (127, 127, 127)]
    for band, expected in enumerate(colors):
        for y in range((band * 4 + 1) * height // 16,
                       (band * 4 + 3) * height // 16, 13):
            for x in range(width // 8, width * 7 // 8, 17):
                offset = (y * width + x) * 3
                actual = tuple(pixels[offset:offset + 3])
                if actual != expected:
                    print(f"Scanout pixel ({x}, {y}) was {actual}, expected {expected}")
                    return 1
    print(f"Verified all four color bands at {width}x{height}")
    return 0


def drm_main(argv):
    parser = argparse.ArgumentParser(
        description="Check a screendump of the DRM check's guest"
    )
    parser.add_argument("screendump", type=Path, help="the picture the runner captured")
    parser.add_argument(
        "--log", type=Path, help="the log the guest's output was written to"
    )
    options = parser.parse_args(argv)
    if not options.screendump.exists():
        print(
            f"{options.screendump}: no such file -- the runner was not asked for a picture, or QEMU would not give one",
            file=sys.stderr,
        )
        return 1
    picture = read_ppm(options.screendump)
    if picture is None:
        return 1
    width, height, body = picture
    print(f"{options.screendump}: {width}x{height}")
    if (width, height) == drm_FALLBACK_CONSOLE:
        print(
            "this is QEMU's own console, not the guest's scanout: the guest never took the display over, or the device it drives is not the machine's primary one (see QEMU_DISPLAY_FLAGS)",
            file=sys.stderr,
        )
        return 1
    points = drm_sample_points(width, height)
    mismatches = []
    before = 0
    colours = set()
    for column, row in points:
        offset = (row * width + column) * 3
        got = (body[offset], body[offset + 1], body[offset + 2])
        colours.add(got)
        if got == drm_not_flipped(column, row, width, height):
            before += 1
        if got != drm_flipped(column, row, width, height):
            mismatches.append(
                (column, row, got, drm_flipped(column, row, width, height))
            )
    print(
        f"sampled {len(points)} pixels, {len(colours)} distinct colours, {len(mismatches)} disagree, {before} still showing the old buffer"
    )
    if mismatches:
        if before == len(points):
            print(
                "the screen is showing the buffer the flip replaced: the flip was reported complete and the picture never moved",
                file=sys.stderr,
            )
        else:
            print(
                f"the picture on the screen is neither buffer the guest painted; the first {min(len(mismatches), 8)} of {len(mismatches)} disagreeing samples:",
                file=sys.stderr,
            )
            for column, row, got, want in mismatches[:8]:
                print(
                    f"  ({column},{row}): {got} on the screen, {want} in the flipped buffer",
                    file=sys.stderr,
                )
        return 1
    if len(colours) < drm_MINIMUM_DISTINCT:
        print(
            f"every sample agrees, but there are only {len(colours)} distinct colours on the surface and the pattern has far more: the picture is flat where it should vary",
            file=sys.stderr,
        )
        return 1
    print("drm: the buffer the flip named is the buffer on the screen")
    return 0


scroll_LINE_COUNT = 400
scroll_PREFIX = "scroll line "
scroll_MARKER = "scroll: the log is long enough to scroll"
scroll_MINIMUM_TRAILING = 16
scroll_MAXIMUM_LAG = 16


def scroll_numbers_on(lines):
    found = []
    for row, text in enumerate(lines):
        stripped = text.strip()
        if not stripped.startswith(scroll_PREFIX):
            continue
        digits = stripped[len(scroll_PREFIX) :].strip()
        if len(digits) != 4 or not digits.isdigit():
            continue
        found.append((row, int(digits)))
    return found


def scroll_main(argv):
    parser = argparse.ArgumentParser(
        description="Check a screendump of the console-scrolling check's guest"
    )
    parser.add_argument("screendump", type=Path, help="the picture the runner captured")
    parser.add_argument(
        "--log", type=Path, help="the log the guest's output was written to"
    )
    options = parser.parse_args(argv)
    if not options.screendump.exists():
        print(
            f"{options.screendump}: no such file -- the runner was not asked for a picture, or QEMU would not give one",
            file=sys.stderr,
        )
        return 1
    picture = read_ppm(options.screendump)
    if picture is None:
        return 1
    width, height, body = picture
    print(f"{options.screendump}: {width}x{height}")
    if (width, height) == (720, 400):
        print(
            "this is QEMU's own console, not the guest's scanout: the guest never took the display over, or the device it drives is not the machine's primary one (see QEMU_DISPLAY_FLAGS)",
            file=sys.stderr,
        )
        return 1
    glyphs, order = fbcon_read_font(
        Path(__file__).resolve().parents[1] / "drivers/fbcon/font.h"
    )
    if not glyphs:
        print(
            "the console's font has no glyphs in it, so nothing on the screen can be read",
            file=sys.stderr,
        )
        return 1
    print(f"the console's font: {len(order)} glyphs")
    lines, matched, unmatched, distinct = fbcon_read_screen(width, height, body, glyphs)
    print(
        f"{len(lines)} rows, {matched} letters, {unmatched} cells that are not this font, {len(distinct)} distinct letters"
    )
    screen = "\n".join(lines)
    print("---")
    for text in lines:
        print(f"|{text}|")
    print("---")
    found = scroll_numbers_on(lines)
    if not found:
        print(
            f"no line of the form '{scroll_PREFIX}NNNN' is on the screen at all, so the console did not draw the numbered log",
            file=sys.stderr,
        )
        print(screen, file=sys.stderr)
        return 1
    last_written = scroll_LINE_COUNT - 1
    on_screen = {number for _, number in found}
    newest = max(on_screen)
    if last_written - newest > scroll_MAXIMUM_LAG:
        print(
            f"the last line written was {last_written} and the newest on the screen is {newest}: the console is {last_written - newest} lines behind, which is more than it can be from losing a race",
            file=sys.stderr,
        )
        return 1
    last_written = newest
    rows = {number: row for row, number in found}
    trailing = [last_written]
    while trailing[0] - 1 in rows and rows[trailing[0] - 1] == rows[trailing[0]] - 1:
        trailing.insert(0, trailing[0] - 1)
        if len(trailing) >= scroll_MINIMUM_TRAILING:
            break
    if len(trailing) < scroll_MINIMUM_TRAILING:
        print(
            f"only {len(trailing)} consecutive numbered lines are on the screen, ending at the last one written; the screen has room for more, so lines in the middle of the run are missing or out of order",
            file=sys.stderr,
        )
        print(screen, file=sys.stderr)
        return 1
    print(
        f"{len(trailing)} consecutive lines, {trailing[0]} through {trailing[-1]}, each one row above the next: the log scrolled"
    )
    print("fbcon: the end of the log is on the screen, in order")
    return 0


evdev_NAMES = re.compile(
    "evdev: two devices, at (/dev/input/event0) and (/dev/input/event1)$"
)
evdev_ANSI = re.compile("\\x1b\\[[0-9;]*m")
evdev_EXPECTED = ["/dev/input/event0", "/dev/input/event1"]
evdev_SHARED = "evdev: the node's second reader was handed the same keystroke"


def markers_main(argv):
    """Require the stages of a merged check to have each reported in turn.

    One boot that runs several stages can only be trusted if every stage said
    so: the guest's last marker proves the last stage and nothing before it.
    Stages a boot runs beside each other rather than after each other say so
    in whatever order they finish, which is what --unordered is for.
    """
    parser = argparse.ArgumentParser(description="Check a merged check's log")
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument(
        "--marker",
        action="append",
        default=[],
        help="a stage's marker, in the order the stages run",
    )
    parser.add_argument(
        "--unordered",
        action="store_true",
        help="require every marker, without the order they report in",
    )
    parser.add_argument(
        "--forbid",
        action="append",
        default=[],
        help="text the log must not contain; [ERROR] unless given",
    )
    parser.add_argument("extra", nargs="*", help=argparse.SUPPRESS)
    options = parser.parse_args(argv)
    if not options.marker:
        parser.error("give at least one --marker")
    try:
        text = options.log.read_text(errors="replace")
    except OSError as error:
        print(f"markers: {error}", file=sys.stderr)
        return 1
    if options.unordered:
        for marker in options.marker:
            if marker not in text:
                print(f"markers: {marker!r} is missing", file=sys.stderr)
                return 1
    else:
        position = 0
        for marker in options.marker:
            found = text.find(marker, position)
            if found < 0:
                where = "out of order" if marker in text else "missing"
                print(f"markers: {marker!r} is {where}", file=sys.stderr)
                return 1
            position = found + len(marker)
    for word in options.forbid or ("[ERROR]",):
        if word in text:
            print(f"markers: the log contains {word!r}", file=sys.stderr)
            return 1
    order = "any order" if options.unordered else "in order"
    print(
        f"markers: {len(options.marker)} stage(s) reported {order}; "
        f"{options.log}"
    )
    return 0


def pcm_main(argv):
    import array
    import wave

    parser = argparse.ArgumentParser()
    parser.add_argument("recording", type=Path)
    options = parser.parse_args(argv)
    with wave.open(str(options.recording), "rb") as stream:
        if stream.getsampwidth() != 2 or stream.getnchannels() != 2:
            raise ValueError("Expected stereo 16-bit PCM")
        samples = array.array("h", stream.readframes(stream.getnframes()))
        rate = stream.getframerate()
    if sys.byteorder != "little":
        samples.byteswap()
    # The probe alternates polarity every 32 input frames at 48 kHz.
    # Count transitions after resampling, ignoring quiet launch/exit frames.
    for channel in (samples[::2], samples[1::2]):
        active = [v > 0 for v in channel if abs(v) > 500]
        edges = sum(a != b for a, b in zip(active, active[1:]))
        if len(active) < rate * 0.85 or not 1400 <= edges <= 1600:
            raise ValueError(f"Unexpected PCM output ({len(active)} active frames, {edges} transitions)")
    print(f"Verified stereo output at {rate} Hz")
    return 0


def sdl3_main(argv):
    parser = argparse.ArgumentParser(description="Check SDL3 video and audio output")
    parser.add_argument("--recording", required=True)
    parser.add_argument("screendump")
    options = parser.parse_args(argv)
    return pcm_main([options.recording]) or weston_main([options.screendump])


CHECKERS = {
    "sdl3": sdl3_main,
    "pcm": pcm_main,
    "ext2": ext2_main,
    "display": display_main,
    "fbcon": fbcon_main,
    "drm": drm_main,
    "weston": weston_main,
    "xwayland": xwayland_main,
    "scroll": scroll_main,
    "markers": markers_main,
}


def main(name, argv):
    if name not in CHECKERS:
        raise ValueError(f"unknown verifier {name!r}")
    return CHECKERS[name](argv) or 0
