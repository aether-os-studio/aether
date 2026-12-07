#!/usr/bin/env python3
"""Aether's build configuration: a small Kconfig of boolean options.
Option NAME gates `config-NAME` packages and `config NAME` manifest lines."""

import argparse
import os
import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
ARCHITECTURES = ("x86_64", "aarch64", "riscv64", "riscv32")


class ConfigError(Exception):
    pass


class Symbol:
    def __init__(self, name, menu):
        self.name = name
        self.menu = menu
        self.prompt = name
        self.depends = []
        self.defaults = []
        self.help = ""

    def label(self):
        return "config-" + self.name


# ---------------------------------------------------------------------------
# Expressions: symbols, y, n, !, &&, || and parentheses.

TOKEN = re.compile(r"\s*(\|\||&&|!|\(|\)|[A-Za-z0-9_]+)")


def tokenize(text):
    tokens, position = [], 0
    text = text.rstrip()
    while position < len(text):
        match = TOKEN.match(text, position)
        if match is None:
            raise ConfigError(f"cannot parse expression '{text}'")
        tokens.append(match.group(1))
        position = match.end()
    return tokens


def parse_expression(text):
    tokens = tokenize(text)
    position = 0

    def peek():
        return tokens[position] if position < len(tokens) else None

    def take():
        nonlocal position
        position += 1
        return tokens[position - 1]

    def primary():
        token = take() if peek() is not None else None
        if token == "!":
            return ("not", primary())
        if token == "(":
            inner = disjunction()
            if take() != ")":
                raise ConfigError(f"unbalanced parentheses in '{text}'")
            return inner
        if token is None or not re.fullmatch(r"[A-Za-z0-9_]+", token):
            raise ConfigError(f"unexpected '{token}' in '{text}'")
        return ("symbol", token)

    def conjunction():
        node = primary()
        while peek() == "&&":
            take()
            node = ("and", node, primary())
        return node

    def disjunction():
        node = conjunction()
        while peek() == "||":
            take()
            node = ("or", node, conjunction())
        return node

    node = disjunction()
    if peek() is not None:
        raise ConfigError(f"trailing '{peek()}' in '{text}'")
    return node


def evaluate(node, values):
    kind = node[0]
    if kind == "symbol":
        if node[1] in ("y", "n"):
            return node[1] == "y"
        return values.get(node[1], False)
    if kind == "not":
        return not evaluate(node[1], values)
    if kind == "and":
        return evaluate(node[1], values) and evaluate(node[2], values)
    return evaluate(node[1], values) or evaluate(node[2], values)


# ---------------------------------------------------------------------------
# The Kconfig file.

def load(path=ROOT / "Kconfig"):
    symbols, menus = [], []
    title = "Configuration"
    current = None
    in_help, help_indent = False, None
    for number, raw in enumerate(Path(path).read_text().splitlines(), start=1):
        if in_help:
            if not raw.strip():
                current.help += "\n" if current.help else ""
                continue
            indent = len(raw) - len(raw.lstrip())
            if help_indent is None:
                help_indent = indent
            if indent >= help_indent and indent > 0:
                current.help += raw.strip() + "\n"
                continue
            in_help = False
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        word, _, rest = line.partition(" ")
        rest = rest.strip()
        try:
            if word == "mainmenu":
                title = unquote(rest)
            elif word == "menu":
                menus.append(unquote(rest))
                current = None
            elif word == "endmenu":
                if not menus:
                    raise ConfigError("endmenu without menu")
                menus.pop()
                current = None
            elif word == "config":
                if not re.fullmatch(r"[A-Z0-9_]+", rest):
                    raise ConfigError(f"invalid option name '{rest}'")
                if any(symbol.name == rest for symbol in symbols):
                    raise ConfigError(f"option {rest} declared twice")
                current = Symbol(rest, " / ".join(menus))
                symbols.append(current)
            elif current is None:
                raise ConfigError(f"'{word}' outside an option")
            elif word == "bool":
                current.prompt = unquote(rest) if rest else current.name
            elif word == "depends" and rest.startswith("on "):
                current.depends.append(parse_expression(rest[3:]))
            elif word == "default":
                value, _, condition = rest.partition(" if ")
                current.defaults.append((
                    parse_expression(value),
                    parse_expression(condition) if condition else None,
                ))
            elif word == "help":
                in_help, help_indent = True, None
            else:
                raise ConfigError(f"unknown keyword '{word}'")
        except ConfigError as error:
            raise ConfigError(f"{path}:{number}: {error}") from None
    if menus:
        raise ConfigError(f"{path}: menu '{menus[-1]}' is not closed")
    for symbol in symbols:
        symbol.help = symbol.help.strip()
    return title, symbols


def unquote(text):
    if len(text) >= 2 and text[0] == text[-1] == '"':
        return text[1:-1]
    raise ConfigError(f"expected a quoted string, found '{text}'")


def architecture_symbols(arch):
    if arch not in ARCHITECTURES:
        raise ConfigError(f"unknown architecture '{arch}'")
    return {"ARCH_" + name.upper(): name == arch for name in ARCHITECTURES}


def available(symbol, values):
    return all(evaluate(node, values) for node in symbol.depends)


def default_of(symbol, values):
    for value, condition in symbol.defaults:
        if condition is None or evaluate(condition, values):
            return evaluate(value, values)
    return False


def resolve(symbols, arch, chosen=None):
    """Every option's value: the choice where allowed, else its default."""
    chosen = chosen or {}
    values = architecture_symbols(arch)
    # Iterate to a fixed point so options may depend on later ones.
    for _ in range(len(symbols) + 1):
        changed = False
        for symbol in symbols:
            if not available(symbol, values):
                value = False
            elif symbol.name in chosen:
                value = chosen[symbol.name]
            else:
                value = default_of(symbol, values)
            if values.get(symbol.name) != value:
                values[symbol.name] = value
                changed = True
        if not changed:
            break
    return {symbol.name: values[symbol.name] for symbol in symbols}


# ---------------------------------------------------------------------------
# .config files.

SET = re.compile(r"^CONFIG_([A-Z0-9_]+)=(y|n)$")
UNSET = re.compile(r"^# CONFIG_([A-Z0-9_]+) is not set$")


def read_config(path, symbols=None):
    chosen = {}
    path = Path(path)
    if not path.exists():
        return chosen
    known = None if symbols is None else {symbol.name for symbol in symbols}
    for number, raw in enumerate(path.read_text().splitlines(), start=1):
        line = raw.strip()
        match = SET.match(line) or UNSET.match(line)
        if match is None:
            if line and not line.startswith("#"):
                raise ConfigError(f"{path}:{number}: cannot parse '{line}'")
            continue
        name = match.group(1)
        if known is not None and name not in known:
            print(f"kconfig: {path}:{number}: ignoring unknown option {name}",
                  file=sys.stderr)
            continue
        chosen[name] = match.re is SET and match.group(2) == "y"
    return chosen


def format_config(symbols, values, title, only=None):
    lines = [f"# {title}", "# Written by tools/kconfig.py; edit with `make menuconfig`."]
    menu = None
    for symbol in symbols:
        if only is not None and symbol.name not in only:
            continue
        if symbol.menu != menu:
            menu = symbol.menu
            lines += ["", f"# {menu}" if menu else "#"]
        if values[symbol.name]:
            lines.append(f"CONFIG_{symbol.name}=y")
        else:
            lines.append(f"# CONFIG_{symbol.name} is not set")
    return "\n".join(lines) + "\n"


def write_if_changed(path, text):
    path = Path(path)
    if path.exists() and path.read_text() == text:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(text)
    os.replace(temporary, path)


def values_for(arch, config=None, kconfig=ROOT / "Kconfig"):
    """The architecture symbols and resolved options used by image manifests."""
    _, symbols = load(kconfig)
    chosen = read_config(config, symbols) if config is not None else {}
    return {**architecture_symbols(arch), **resolve(symbols, arch, chosen)}


def selects(condition, values):
    """Evaluate a manifest condition, rejecting unknown options."""
    expression = parse_expression(condition)
    for name in tokenize(condition):
        if re.fullmatch(r"[A-Za-z0-9_]+", name) and name not in ("y", "n"):
            if name not in values:
                raise ConfigError(f"unknown configuration option '{name}'")
    return evaluate(expression, values)


# ---------------------------------------------------------------------------
# menuconfig

def menuconfig(title, symbols, arch, chosen):
    import curses

    def run(screen):
        curses.curs_set(0)
        curses.use_default_colors()
        selected, top, message = 0, 0, ""
        dirty = False
        rows = []
        menu = None
        for index, symbol in enumerate(symbols):
            if symbol.menu != menu:
                menu = symbol.menu
                rows.append(("menu", menu))
            rows.append(("symbol", index))
        choices = [index for index, row in enumerate(rows) if row[0] == "symbol"]
        while True:
            values = resolve(symbols, arch, chosen)
            context = dict(architecture_symbols(arch), **values)
            height, width = screen.getmaxyx()
            body = max(1, height - 4)
            row = choices[selected]
            if row < top:
                top = row
            elif row >= top + body:
                top = row - body + 1
            screen.erase()
            heading = f" {title} ({arch}) "
            screen.addnstr(0, 0, heading.ljust(width), width - 1, curses.A_REVERSE)
            for line in range(body):
                index = top + line
                if index >= len(rows):
                    break
                kind, payload = rows[index]
                if kind == "menu":
                    screen.addnstr(line + 1, 1, f"--- {payload} ---", width - 2,
                                   curses.A_BOLD)
                    continue
                symbol = symbols[payload]
                usable = available(symbol, context)
                mark = ("[*]" if values[symbol.name] else "[ ]") if usable else "-x-"
                text = f"  {mark} {symbol.prompt}"
                if symbol.name in chosen and usable:
                    text += "" if chosen[symbol.name] == default_of(symbol, context) else "  (changed)"
                attribute = curses.A_REVERSE if index == row else 0
                if not usable:
                    attribute |= curses.A_DIM
                screen.addnstr(line + 1, 1, text, width - 2, attribute)
            symbol = symbols[rows[row][1]]
            hint = f"CONFIG_{symbol.name}"
            if symbol.depends and not available(symbol, context):
                hint += "  (its dependencies are not met)"
            screen.addnstr(height - 3, 1, hint, width - 2, curses.A_DIM)
            keys = "space toggle  ? help  d default  s save  q quit"
            screen.addnstr(height - 2, 1, message or keys, width - 2)
            message = ""
            screen.refresh()
            key = screen.getch()
            if key in (curses.KEY_UP, ord("k")):
                selected = max(0, selected - 1)
            elif key in (curses.KEY_DOWN, ord("j")):
                selected = min(len(choices) - 1, selected + 1)
            elif key in (ord(" "), ord("\n"), ord("y"), ord("n")):
                if not available(symbol, context):
                    message = f"{symbol.name} is unavailable here"
                    continue
                value = {ord("y"): True, ord("n"): False}.get(key, not values[symbol.name])
                chosen[symbol.name] = value
                dirty = True
            elif key == ord("d"):
                chosen.pop(symbol.name, None)
                dirty = True
            elif key == ord("?"):
                show_help(screen, symbol)
            elif key == ord("s"):
                return True
            elif key in (ord("q"), 27):
                if not dirty:
                    return False
                screen.addnstr(height - 2, 1, "Save changes? [y/n]".ljust(width - 2),
                               width - 2, curses.A_BOLD)
                answer = screen.getch()
                if answer in (ord("y"), ord("Y")):
                    return True
                if answer in (ord("n"), ord("N")):
                    return False

    def show_help(screen, symbol):
        screen.erase()
        height, width = screen.getmaxyx()
        lines = [f"CONFIG_{symbol.name}: {symbol.prompt}", ""]
        lines += (symbol.help or "No help for this option.").splitlines()
        if symbol.depends:
            lines += ["", "Depends on: " + " && ".join(show(n) for n in symbol.depends)]
        lines += ["", "Press any key."]
        for index, text in enumerate(lines[: height - 1]):
            screen.addnstr(index, 1, text, width - 2)
        screen.refresh()
        screen.getch()

    return curses.wrapper(run)


def show(node):
    kind = node[0]
    if kind == "symbol":
        return node[1]
    if kind == "not":
        return "!" + show(node[1])
    operator = " && " if kind == "and" else " || "
    return "(" + show(node[1]) + operator + show(node[2]) + ")"


# ---------------------------------------------------------------------------

def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--kconfig", default=str(ROOT / "Kconfig"))
    parser.add_argument("--arch", default=os.environ.get("ARCH", "x86_64"))
    parser.add_argument("--config", default=os.environ.get("CONFIG", str(ROOT / ".config")))
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("defconfig", help="write every default to the config")
    commands.add_parser("olddefconfig", help="keep choices, default new options")
    commands.add_parser("menuconfig", help="edit the config interactively")
    save = commands.add_parser("savedefconfig", help="write only non-default choices")
    save.add_argument("-o", "--output", default="defconfig")
    resolve_command = commands.add_parser("resolve", help="write every option's value")
    resolve_command.add_argument("-o", "--output", required=True)
    packages = commands.add_parser("packages", help="resolve a distribution package list")
    packages.add_argument("manifest", type=Path)
    commands.add_parser("labels", help="print the package labels to ban")
    commands.add_parser("show", help="print every option's value")
    set_command = commands.add_parser("set", help="set options: NAME=y|n ...")
    set_command.add_argument("assignments", nargs="+")
    options = parser.parse_args()

    try:
        title, symbols = load(options.kconfig)
        chosen = read_config(options.config, symbols)
        command = options.command
        if command == "defconfig":
            chosen = {}
        if command in ("defconfig", "olddefconfig"):
            values = resolve(symbols, options.arch, chosen)
            write_if_changed(options.config, format_config(symbols, values, title))
            print(f"kconfig: wrote {options.config}")
        elif command == "set":
            for assignment in options.assignments:
                name, _, value = assignment.partition("=")
                name = name.removeprefix("CONFIG_")
                if value not in ("y", "n") or name not in {s.name for s in symbols}:
                    raise ConfigError(f"invalid assignment '{assignment}'")
                chosen[name] = value == "y"
            values = resolve(symbols, options.arch, chosen)
            for name, value in chosen.items():
                if values[name] != value:
                    print(f"kconfig: {name} stays {'y' if values[name] else 'n'}: "
                          "its dependencies are not met", file=sys.stderr)
            write_if_changed(options.config, format_config(symbols, values, title))
        elif command == "menuconfig":
            if menuconfig(title, symbols, options.arch, chosen):
                values = resolve(symbols, options.arch, chosen)
                write_if_changed(options.config, format_config(symbols, values, title))
                print(f"kconfig: wrote {options.config}")
        elif command == "savedefconfig":
            values = resolve(symbols, options.arch, chosen)
            context = dict(architecture_symbols(options.arch), **values)
            changed = {s.name for s in symbols
                       if values[s.name] != default_of(s, context)
                       and available(s, context)}
            write_if_changed(options.output,
                             format_config(symbols, values, title, changed))
            print(f"kconfig: wrote {options.output}")
        elif command == "resolve":
            values = resolve(symbols, options.arch, chosen)
            write_if_changed(options.output, format_config(symbols, values, title))
        elif command == "packages":
            values = resolve(symbols, options.arch, chosen)
            packages = set()
            for number, line in enumerate(options.manifest.read_text().splitlines(), 1):
                fields = line.partition("#")[0].split()
                if fields[:1] == ["config"]:
                    if len(fields) < 3:
                        raise ConfigError(f"{options.manifest}:{number}: incomplete config gate")
                    if not selects(fields[1], values):
                        continue
                    fields = fields[2:]
                packages.update(fields)
            for name in sorted(packages):
                print(name)
        elif command == "labels":
            values = resolve(symbols, options.arch, chosen)
            print(" ".join(s.label() for s in symbols if not values[s.name]))
        elif command == "show":
            values = resolve(symbols, options.arch, chosen)
            for symbol in symbols:
                print(f"CONFIG_{symbol.name}={'y' if values[symbol.name] else 'n'}")
    except ConfigError as error:
        print(f"kconfig: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
