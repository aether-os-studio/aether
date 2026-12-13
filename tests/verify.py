import argparse
import array
import hashlib
import io
import json
import re
import statistics
import struct
import subprocess
import sys
import wave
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


def evdev_named(log):
    for line in evdev_ANSI.sub("", log).splitlines():
        found = evdev_NAMES.search(line)
        if found:
            return list(found.groups())
    return None


def evdev_main(argv):
    parser = argparse.ArgumentParser(description="Validate guest artifacts")
    parser.add_argument(
        "log", type=Path, help="the guest's log, as the runner wrote it"
    )
    options = parser.parse_args(argv)
    if not options.log.exists():
        print(f"{options.log}: no such file", file=sys.stderr)
        return 1
    log = options.log.read_text(errors="replace")
    found = evdev_named(log)
    if found is None:
        print(
            f"the guest never named the event nodes it found in {options.log}",
            file=sys.stderr,
        )
        return 1
    if found != evdev_EXPECTED:
        print(
            f"the guest found {found}, and the machine has a keyboard and a mouse behind one i8042 -- so it should have found {evdev_EXPECTED}",
            file=sys.stderr,
        )
        return 1
    if evdev_SHARED not in evdev_ANSI.sub("", log):
        print(
            f"the guest's second reader of /dev/input/event0 was not handed the keystroke in {options.log} -- both readers of a node are owed the whole stream",
            file=sys.stderr,
        )
        return 1
    print(
        f"evdev: the guest found the {len(evdev_EXPECTED)} devices the machine has, one node each, and two readers of one node were handed the same keystroke"
    )
    return 0


cmdline_LINE = re.compile("^cmdline: \\[(.*)\\]$")
cmdline_ANSI = re.compile("\\x1b\\[[0-9;]*m")
cmdline_LEVEL = re.compile("^\\[(?:TRACE|DEBUG|INFO|WARN|ERROR)\\] ")


def cmdline_clean(raw):
    return cmdline_LEVEL.sub("", cmdline_ANSI.sub("", raw).strip())


def cmdline_read_line(log):
    found = []
    for raw in log.read_text(errors="replace").splitlines():
        match = cmdline_LINE.match(cmdline_clean(raw))
        if match is not None:
            found.append(match.group(1))
    if len(found) != 1:
        print(
            f"the guest printed its command line {len(found)} times, not once",
            file=sys.stderr,
        )
        return None
    return found[0]


def cmdline_missing(words, expected):
    at = 0
    for word in expected:
        while at < len(words) and words[at] != word:
            at += 1
        if at == len(words):
            return word
        at += 1
    return None


def cmdline_main(argv):
    parser = argparse.ArgumentParser(
        description="Check the command line the guest read back"
    )
    parser.add_argument(
        "image",
        type=Path,
        nargs="?",
        help="the disk the check booted, which this does not read",
    )
    parser.add_argument(
        "--log",
        type=Path,
        required=True,
        help="the log the guest's output was written to",
    )
    parser.add_argument(
        "--expect", required=True, help="the command line the bootloader was given"
    )
    options = parser.parse_args(argv)
    if not options.log.exists():
        print(f"{options.log}: no such file", file=sys.stderr)
        return 1
    line = cmdline_read_line(options.log)
    if line is None:
        return 1
    expected = options.expect.split()
    if not expected:
        print("--expect was given no words to look for", file=sys.stderr)
        return 1
    words = line.split()
    print(f"the guest read back: {line}")
    print(f"the bootloader was given: {options.expect}")
    absent = cmdline_missing(words, expected)
    if absent is not None:
        print(
            f"the guest's command line has no {absent!r} where the bootloader was given one",
            file=sys.stderr,
        )
        print(f"  bootloader: {' '.join(expected)}", file=sys.stderr)
        print(f"  guest:      {' '.join(words)}", file=sys.stderr)
        return 1
    print("cmdline: every word the bootloader was given reached userland")
    return 0


df_LINE = re.compile(
    "^df: \\[(\\S+)\\s+(\\d+)\\s+(\\d+)\\s+(\\d+)\\s+(\\d+)%\\s+(\\S+)\\]$"
)


def df_fields(image):
    run = subprocess.run(["dumpe2fs", "-h", str(image)], capture_output=True, text=True)
    if run.returncode != 0:
        print(
            f"dumpe2fs could not read {image}:\n{run.stdout}{run.stderr}",
            file=sys.stderr,
        )
        return None
    found = {}
    for line in run.stdout.splitlines():
        name, separator, value = line.partition(":")
        if separator:
            found[name.strip()] = value.strip()
    return found


df_ANSI = re.compile("\\x1b\\[[0-9;]*m")
df_LEVEL = re.compile("^\\[(?:TRACE|DEBUG|INFO|WARN|ERROR)\\] ")


def df_clean(raw):
    return df_LEVEL.sub("", df_ANSI.sub("", raw).strip())


def df_read_lines(log):
    lines = []
    for raw in log.read_text(errors="replace").splitlines():
        text = df_clean(raw)
        if not text.startswith("df: ["):
            continue
        match = df_LINE.match(text)
        if match is None:
            print(
                f"the guest printed a line df cannot have produced: {raw!r}",
                file=sys.stderr,
            )
            return None
        source, total, used, avail, capacity, mount = match.groups()
        lines.append(
            {
                "source": source,
                "total": int(total),
                "used": int(used),
                "avail": int(avail),
                "capacity": int(capacity),
                "mount": mount,
            }
        )
    return lines


def df_for_mount(lines, mount):
    found = [line for line in lines if line["mount"] == mount]
    if len(found) != 1:
        print(
            f"the guest reported on {mount} {len(found)} times, not once",
            file=sys.stderr,
        )
        return None
    return found[0]


def df_compare(left, right):
    return [
        (name, left[name], value)
        for name, value in right.items()
        if left[name] != value
    ]


def df_main(argv):
    parser = argparse.ArgumentParser(
        description="Check a df run in the guest against the disk it read"
    )
    parser.add_argument(
        "image", type=Path, help="the filesystem the guest was given as a disk"
    )
    parser.add_argument(
        "--log",
        type=Path,
        required=True,
        help="the log the guest's df output was written to",
    )
    parser.add_argument(
        "--device",
        default="/dev/vda",
        help="the device node the script mounts (tests/fixtures/df.sh)",
    )
    parser.add_argument(
        "--disk-mount", default="/mnt2", help="the path the script mounts it at"
    )
    parser.add_argument(
        "--tmpfs-mount",
        default="/tmp",
        help="the tmpfs the script asks df about as well",
    )
    options = parser.parse_args(argv)
    for path in (options.image, options.log):
        if not path.exists():
            print(f"{path}: no such file", file=sys.stderr)
            return 1
    superblock = df_fields(options.image)
    if superblock is None:
        return 1
    try:
        block_size = int(superblock["Block size"])
        blocks = int(superblock["Block count"])
        free = int(superblock["Free blocks"])
        reserved = int(superblock["Reserved block count"])
    except KeyError as missing:
        print(f"{options.image}: dumpe2fs did not report {missing}", file=sys.stderr)
        return 1
    lines = df_read_lines(options.log)
    if lines is None:
        return 1
    disk = df_for_mount(lines, options.disk_mount)
    tmpfs = df_for_mount(lines, options.tmpfs_mount)
    if disk is None or tmpfs is None:
        print(f"the guest printed {len(lines)} lines: {lines}", file=sys.stderr)
        return 1
    scale = block_size // 1024
    expected = {
        "source": options.device,
        "total": blocks * scale,
        "used": (blocks - free) * scale,
        "avail": (free - reserved) * scale,
    }
    print(
        f"{options.image}: {blocks} blocks of {block_size} bytes, {free} free, {reserved} reserved"
    )
    print(
        f"df says: source {disk['source']}, {disk['total']} blocks, {disk['used']} used, {disk['avail']} available"
    )
    differences = df_compare(disk, expected)
    if differences:
        print("df and the filesystem disagree:", file=sys.stderr)
        for field, got, want in differences:
            print(
                f"  {field}: df says {got}, the superblock says {want}", file=sys.stderr
            )
        return 1
    print(f"df on {options.tmpfs_mount} says {tmpfs['total']} blocks of 1024 bytes")
    # tmpfs grows with available memory rather than a fixed arena.
    if (tmpfs["source"] != "tmpfs" or tmpfs["total"] <= 0 or
            tmpfs["used"] + tmpfs["avail"] != tmpfs["total"]):
        print(f"inconsistent tmpfs space accounting: {tmpfs}", file=sys.stderr)
        return 1
    if tmpfs["total"] == disk["total"]:
        print("the tmpfs reports what the disk does", file=sys.stderr)
        return 1
    print("df: the numbers df printed are the ones the filesystems hold")
    return 0


def ipc_latency_read_run(path):
    text = path.read_text(errors="replace")
    if (
        "ipc-latency: done" not in text
        or "ipc-latency: FAIL" in text
        or "fault: thread" in text
    ):
        raise ValueError(f"{path}: incomplete or failed benchmark")
    metadata = re.search(
        "ipc-latency: cpus=(\\d+) samples=(\\d+) warmup=(\\d+) ticks_per_ns=([\\d.]+)",
        text,
    )
    if not metadata:
        raise ValueError(f"{path}: missing measurement metadata")
    cpus, samples, warmup = map(int, metadata.groups()[:3])
    version = re.search("\\bversion=(\\d+)", text)
    version = int(version[1]) if version else 1
    if version not in (1, 2, 3, 4, 5, 6, 7, 8) or cpus < 1:
        raise ValueError(f"{path}: unsupported measurement version or CPU count")
    modes = ("call", "poll") if version >= 4 else ("call", "poll", "hybrid")
    metrics = {}
    integer_fields = {"n", "over1us", "over10us", "over100us", "over1ms", "busy"}
    for line in text.splitlines():
        if not line.startswith("ipc-latency: metric="):
            continue
        fields = dict((part.split("=", 1) for part in line.split()[1:]))
        name = fields.pop("metric")
        if name in metrics or fields.pop("unit") != "ns":
            raise ValueError(f"{path}: repeated metric or unsupported unit")
        fields = {
            key: int(value) if key in integer_fields else float(value)
            for key, value in fields.items()
        }
        quantiles = [fields[key] for key in ("min", "p50", "p99", "p999", "max")]
        misses = [
            fields[key] for key in ("over1ms", "over100us", "over10us", "over1us")
        ]
        if (
            fields["n"] <= 0
            or quantiles != sorted(quantiles)
            or quantiles[0] < 0
            or (not fields["min"] <= fields["mean"] <= fields["max"])
            or (misses != sorted(misses))
            or (not 0 <= misses[0] <= misses[-1] <= fields["n"])
        ):
            raise ValueError(f"{path}: inconsistent statistics for {name}")
        for field, threshold in (
            ("over1us", 1000),
            ("over10us", 10000),
            ("over100us", 100000),
            ("over1ms", 1000000),
        ):
            if (
                fields["max"] > threshold + 0.05
                and fields[field] == 0
                or (fields["max"] < threshold - 0.05 and fields[field] != 0)
            ):
                raise ValueError(f"{path}: maximum and miss count disagree for {name}")
        fields["all_samples_within_1us"] = fields["over1us"] == 0
        metrics[name] = fields
    expected = {
        "timer-pair",
        "full-return",
        "reclaim-256",
        "contended-attempt",
        "call-rtt-0-samecpu-idle",
        "hybrid-rtt-8-samecpu-idle",
        "call-rtt-8-samecpu-load8",
    }
    if version >= 2 or "call-rtt-8-samecpu-idle-spaces" in metrics:
        expected.add("call-rtt-8-samecpu-idle-spaces")
        if cpus >= 2:
            expected.update((f"{mode}-rtt-8-crosscpu-idle-spaces" for mode in modes))
    if version >= 2 or "call-rtt-8-samecpu-load8-sustained" in metrics:
        expected.add("call-rtt-8-samecpu-load8-sustained")
        progress = re.findall(
            "ipc-latency: sustained-load-worker=(\\d+) turns=(\\d+)", text
        )
        if (
            len(progress) != 8
            or {int(row[0]) for row in progress} != set(range(8))
            or any((int(row[1]) == 0 for row in progress))
        ):
            raise ValueError(f"{path}: load workers starved during sustained IPC")
    if version >= 4:
        expected.discard("hybrid-rtt-8-samecpu-idle")
        expected.add("call-rtt-8-samecpu-idle")
    expected.update((f"send-{size}" for size in (0, 8, 24, 64)))
    if version >= 3:
        expected.update((f"send-watch-{fanout}" for fanout in (1, 8, 64)))
    if version >= 5:
        expected.add("send-watch-chain-128")
    if version >= 6:
        expected.update(
            f"call-rtt-8-samecpu-deadlines{count}" for count in (1, 8, 64, 256)
        )
    if version >= 7:
        expected.update(
            f"futex-miss-collisions{count}" for count in (1, 8, 64, 256, 1024)
        )
        if cpus >= 2:
            expected.add("call-rtt-8-samecpu-futex1024")
            progress = re.findall("ipc-latency: futex-load attempts=(\\d+)", text)
            if len(progress) != 1 or int(progress[0]) == 0:
                raise ValueError(f"{path}: futex load made no progress during IPC")
    if cpus >= 2:
        expected.update(
            (
                f"{mode}-rtt-{size}-crosscpu-idle"
                for mode in modes
                for size in (0, 8, 64)
            )
        )
        expected.update((f"{mode}-rtt-8-crosscpu-load8" for mode in modes))
    if expected != metrics.keys():
        raise ValueError(
            f"{path}: unexpected metric inventory: {expected ^ metrics.keys()}"
        )
    for name, fields in metrics.items():
        count = (
            20000
            if name.endswith("-sustained")
            else 16000
            if name == "contended-attempt"
            else 2000
            if name == "reclaim-256"
            else 256
            if version < 8 and name.startswith("call-rtt") and "load8" in name
            else samples
        )
        if fields["n"] != count:
            raise ValueError(
                f"{path}: {name} has {fields['n']} samples, expected {count}"
            )
    loads = re.findall("ipc-latency: load-worker=(\\d+) cpu=(\\d+) turns=(\\d+)", text)
    if (
        len(loads) != 8
        or {int(row[0]) for row in loads} != set(range(8))
        or any((int(row[2]) == 0 for row in loads))
    ):
        raise ValueError(f"{path}: CPU load workers did not all run")
    contention = re.search(
        "ipc-latency: contention accepted=(\\d+) received=(\\d+) busy=(\\d+)", text
    )
    if (
        not contention
        or contention[1] != contention[2]
        or int(contention[1]) + int(contention[3]) != 16000
        or (int(contention[3]) != metrics["contended-attempt"]["busy"])
    ):
        raise ValueError(f"{path}: contention delivery accounting mismatch")
    return {
        "log": str(path),
        "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
        "host_affinity": json.loads(re.search("QEMU AFFINITY: (.+)", text)[1])
        if "QEMU AFFINITY:" in text
        else None,
        "version": version,
        "cpus": cpus,
        "samples": samples,
        "warmup": warmup,
        "load_warmup": int(re.search("load_warmup=(\\d+)", text)[1])
        if "load_warmup=" in text
        else warmup,
        "separate_address_spaces_measured": "call-rtt-8-samecpu-idle-spaces" in metrics,
        "ticks_per_ns": float(metadata[4]),
        "measurement_completed": True,
        "all_metrics_within_1us": all(
            (row["all_samples_within_1us"] for row in metrics.values())
        ),
        "metrics": metrics,
        "load_workers": loads,
    }


def ipc_latency_main(argv):
    parser = argparse.ArgumentParser(description="Validate guest artifacts")
    parser.add_argument("logs", nargs="+", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args(argv)
    try:
        runs = [ipc_latency_read_run(path) for path in args.logs]
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"ipc-latency: {error}\n")
    evidence = {
        "budget_ns": 1000,
        "timestamp_overhead_subtracted": False,
        "observed_maximum_is_wcet_proof": False,
        "runs": runs,
    }
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(evidence, indent=2) + "\n")
    print(
        json.dumps(evidence, indent=2)
        if not args.output
        else f"Validated {len(runs)} runs; evidence: {args.output}; all metrics within 1 us: {all((run['all_metrics_within_1us'] for run in runs))}"
    )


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


def pipewire_main(argv):
    parser = argparse.ArgumentParser(description="Verify realtime PipeWire playback")
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--wav", type=Path, required=True)
    parser.add_argument("--plasma", action="store_true")
    parser.add_argument("extra", nargs="*", help=argparse.SUPPRESS)
    options = parser.parse_args(argv)
    required = ["policy FIFO priority 88", "systemd: PipeWire ALSA playback passed"]
    if options.plasma:
        required.insert(0, "systemd: Plasma desktop session ready")
        required += ["PulseAudio (on PipeWire", "policy FIFO priority 83",
                     "systemd: Pulse playback passed",
                     "plasma-audio: KDE volume feedback submitted",
                     "systemd: Plasma PipeWire audio passed"]
    markers = ["--log", str(options.log),
               "--forbid", "fault: thread", "--forbid", "Segmentation fault"]
    for marker in required:
        markers += ["--marker", marker]
    if markers_main(markers):
        return 1
    try:
        wav = options.wav.read_bytes()
        # QEMU's WAV backend can leave its initial zero-length RIFF/data
        # placeholders at shutdown. Only its exact PCM header is accepted;
        # derive the lengths from the recorded payload without changing it.
        if (len(wav) >= 44 and wav[:8] == b"RIFF\0\0\0\0" and
                wav[8:16] == b"WAVEfmt " and
                wav[16:20] == struct.pack("<I", 16) and
                wav[36:44] == b"data\0\0\0\0"):
            if (len(wav) - 44) % 4 or len(wav) - 8 > 0xffffffff:
                raise ValueError("invalid QEMU PCM recording length")
            wav = (wav[:4] + struct.pack("<I", len(wav) - 8) + wav[8:40] +
                   struct.pack("<I", len(wav) - 44) + wav[44:])
        with wave.open(io.BytesIO(wav), "rb") as recording:
            channels = recording.getnchannels()
            rate = recording.getframerate()
            if channels != 2 or recording.getsampwidth() != 2:
                raise ValueError("expected stereo S16 recording")
            samples = array.array("h", recording.readframes(recording.getnframes()))
        if sys.byteorder != "little":
            samples.byteswap()
        for channel in range(channels):
            signal = samples[channel::channels]
            active = [i for i, sample in enumerate(signal) if abs(sample) > 32]
            segments = []
            for frame in active:
                if not segments or frame - segments[-1][-1] > rate * 0.2:
                    segments.append([])
                segments[-1].append(frame)
            expected = 3 if options.plasma else 1
            if len(segments) != expected:
                raise ValueError(f"channel {channel}: expected {expected} tones, got {len(segments)}")
            for number, segment in enumerate(segments):
                if len(segment) < rate * 0.85:
                    raise ValueError(f"channel {channel}: less than 0.85 s of nonzero audio")
                duration = (segment[-1] - segment[0] + 1) / rate
                if duration > 1.3:
                    raise ValueError(f"channel {channel}: one-second tone took {duration:.3f} s")
                tone = signal[segment[0]:segment[-1] + 1]
                crossings = [i for i, (a, b) in enumerate(zip(tone, tone[1:]))
                             if a <= 0 < b]
                periods = [b - a for a, b in zip(crossings, crossings[1:])]
                if not periods:
                    raise ValueError(f"channel {channel}: no periodic audio")
                # Pitch comes from successive cycles. Silence between cycles
                # is checked separately by active and total playback duration.
                frequency = rate / statistics.median(periods)
                if not 425 <= frequency <= 455:
                    raise ValueError(f"channel {channel}: expected 440 Hz, got {frequency:.1f} Hz")
                print(f"pipewire: channel {channel} tone {number}: {duration:.3f} s, "
                      f"{frequency:.1f} Hz, peak {max(abs(sample) for sample in tone)}")
    except (OSError, ValueError, EOFError, wave.Error) as error:
        print(f"pipewire: {error}", file=sys.stderr)
        return 1
    return 0


CHECKERS = {
    "ext2": ext2_main,
    "display": display_main,
    "fbcon": fbcon_main,
    "drm": drm_main,
    "scroll": scroll_main,
    "evdev": evdev_main,
    "cmdline": cmdline_main,
    "df": df_main,
    "ipc-latency": ipc_latency_main,
    "markers": markers_main,
    "pipewire": pipewire_main,
}


def main(name, argv):
    if name not in CHECKERS:
        raise ValueError(f"unknown verifier {name!r}")
    return CHECKERS[name](argv) or 0
