import fnmatch
import json
import os
import shlex
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))

import qemu as vm
from qemu import command, execute

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "tests/suite.json"


def inventory():
    return json.loads(MANIFEST.read_text())


def expand(values, profiles, active=()):
    result = []
    for value in values:
        if value.startswith("@"):
            name = value[1:]
            if name not in profiles or name in active:
                raise ValueError(f"unknown or recursive profile: {name}")
            result.extend(expand(profiles[name], profiles, (*active, name)))
        else:
            result.append(value)
    return result


def load():
    data = inventory()
    cases = {}
    for name, options in data["host"].items():
        cases[f"host.{name}"] = dict(options, kind="host", name=name)
    for name in data["kernel"]:
        cases[f"kernel.{name}"] = dict(kind="kernel", name=name)
    for name in data["tsan"]:
        cases[f"tsan.{name}"] = dict(
            data["host"][name], kind="host", name=name, profile="tsan"
        )
    for name, options in data["checks"].items():
        cases[f"check.{name}"] = dict(options, kind="check", name=name)
    for name, options in data["native"].items():
        options = dict(options)
        if "check" in options:
            parent = data["checks"][options.pop("check")]
            options.update(
                {
                    key: parent[key]
                    for key in ("expect", "verify", "disk_spec")
                    if key in parent
                }
            )
        cases[f"native.{name}"] = dict(
            options,
            kind="native",
            name=name,
            architectures=options.pop("architectures"),
        )
    return cases


def select(patterns, cases=None):
    cases = load() if cases is None else cases
    selected = {}
    for pattern in patterns:
        if pattern in ("host", "kernel", "check", "native", "tsan"):
            pattern += ".*"
        matches = [name for name in cases if fnmatch.fnmatchcase(name, pattern)]
        if not matches:
            raise ValueError(f"no test matches {pattern!r}")
        selected.update((name, cases[name]) for name in matches)
    return selected


def make_config():
    data = inventory()
    checks = data["checks"]
    lines = ["# Generated test rules."]
    hosts = {name: case for name, case in data["host"].items() if "sources" in case}
    lines += [
        "HOST_NATIVE_CASES := " + " ".join(hosts),
        "TSAN_CASES := " + " ".join(data["tsan"]),
        "TEST_PROGRAMS := " + " ".join(data["programs"]),
    ]
    for variable, predicate in (
        ("CHECKS", lambda c: True),
        ("DISK_CHECKS", lambda c: c.get("disk_required")),
        ("INTERACTIVE_CHECKS", lambda c: c.get("console")),
        ("DISTRO_CHECKS", lambda c: c.get("distro")),
        ("POWEROFF_CHECKS", lambda c: c["mode"] == "poweroff"),
        ("ROOTFS_DISK_CHECKS", lambda c: c.get("disk_spec", {}).get("copy")),
    ):
        lines.append(
            variable + " := " + " ".join(n for n, c in checks.items() if predicate(c))
        )
    for name, case in checks.items():
        for field, value in case.items():
            if isinstance(value, (dict, list, bool)) or field in ("mode", "network"):
                continue
            variable = (
                f"check_{field}_{name}"
                if field in ("artifact", "image", "disk")
                else f"check_{name}_{field}"
            )
            lines.append(f"{variable} := {value}")
        spec = case.get("image_spec")
        programs = set()
        if spec:
            if isinstance(spec, str):
                spec = data["images"][spec]
            for line in expand(spec["files"], data["profiles"]["files"]):
                for token in shlex.split(line):
                    if token.startswith("@build/tests/") and token.endswith(".elf"):
                        programs.add(Path(token).stem)
        for entry in case.get("disk_spec", {}).get("inject", []):
            if entry["source"].startswith("{output}/"):
                programs.add(Path(entry["source"]).stem)
        lines.append(f"check_{name}_programs := " + " ".join(sorted(programs)))
        if case.get("network"):
            response = (
                "cat"
                if case["network"] == "echo"
                else "$(PYTHON) $(abspath tests/run.py) http"
            )
            lines.append(
                f"check_{name}_network := -netdev 'user,id=net0,guestfwd=tcp:10.0.2.100:12345-cmd:{response}' -device virtio-net-pci,netdev=net0"
            )
    for name, case in hosts.items():
        sources = expand(case["sources"], data["source_groups"])
        includes = [
            "-I" + path.replace("{arch}", "$(ARCH)") for path in case["includes"]
        ]
        profiles = ["test"] + (["tsan"] if name in data["tsan"] else [])
        for profile in profiles:
            target = f"$(BUILD)/tests/{name}_{profile}"
            sanitizer = "thread" if profile == "tsan" else "address,undefined"
            flags = (
                "$(HOST_TEST_CFLAGS) -fsanitize=" + sanitizer + " " + " ".join(includes)
            )
            inputs = " ".join(sources)
            lines += [
                f"{target}: {inputs} tests/suite.json tests/suite.py",
                "\t@mkdir -p $(dir $@)",
                f'\t$(HOSTCC) {flags} -MM -MT "$@" {inputs} > $@.d.tmp',
                f"\t$(HOSTCC) {flags} {inputs} -o $@.tmp",
                "\t@mv $@.d.tmp $@.d",
                "\t@mv $@.tmp $@",
                f"-include {target}.d",
            ]
    return "\n".join(lines) + "\n"


def generate_image(name, directory, arch="x86_64"):
    data = inventory()
    case = data["checks"].get(name, {})
    spec = case.get("image_spec", data["images"].get(name))
    if isinstance(spec, str):
        spec = data["images"][spec]
    if spec is None:
        raise ValueError(f"{name}: no generated image specification")
    directory = Path(directory).resolve()
    directory.mkdir(parents=True, exist_ok=True)
    if "boot" in spec:
        boot = expand(data["boots"][spec["boot"]], data["profiles"]["boot"])
        (directory / "boot.conf").write_text("\n".join(boot) + "\n")
    files = (ROOT / spec["manifest"]).read_text().splitlines() if "manifest" in spec else []
    files += expand(spec["files"], data["profiles"]["files"])
    files = [
        line.replace("@generated", "@repo/" + os.path.relpath(directory, ROOT))
        .replace("{loader}", data["platforms"][arch]["loader"])
        for line in files
    ]
    manifest = directory / "image.list"
    manifest.write_text("\n".join(files) + "\n")
    return manifest


def toolchain(arch):
    script = '. "$1" "$2"; exec "$3" -c "$4"'
    probe = "import json,os; print(json.dumps({k:v for k,v in os.environ.items() if k.startswith('AETHER_')}))"
    result = subprocess.run(
        [
            "sh",
            "-eu",
            "-c",
            script,
            "toolchain",
            str(ROOT / "user/tools/toolchain.sh"),
            arch,
            sys.executable,
            probe,
        ],
        text=True,
        capture_output=True,
        cwd=ROOT,
    )
    if result.returncode:
        raise RuntimeError(result.stderr.strip())
    return json.loads(result.stdout)


def build_programs(args):
    data = inventory()
    programs = args.programs or list(data["programs"])
    unknown = set(programs) - data["programs"].keys()
    if unknown:
        raise ValueError(f"unknown programs: {sorted(unknown)}")
    tc = toolchain(args.arch)
    output, sysroot = args.output.resolve(), args.sysroot.resolve()
    output.mkdir(parents=True, exist_ok=True)
    context = dict(
        arch=args.arch,
        output=output,
        sysroot=sysroot,
        host_tools=Path(os.environ.get("AETHER_HOST_TOOLS", ROOT / "build/host")),
    )
    cc, ld, objcopy = [
        shlex.split(tc[key]) for key in ("AETHER_CC", "AETHER_LD", "AETHER_OBJCOPY")
    ]
    includes = [
        "sys/include",
        "sys/libdriver/include",
        "drivers/block/libblockfs/include",
        "drivers/gpu/libdrmdrv/include",
        "tests/include",
        "sys/libnative/include",
    ]
    native = [
        *("-I" + str(ROOT / path) for path in includes),
        "-std=c11",
        "-O3",
        "-g",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-fno-common",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wshadow",
        "-Wconversion",
        "-Wstrict-prototypes",
        "--target=" + tc["AETHER_BARE_TRIPLE"],
        *shlex.split(tc["AETHER_BARE_CFLAGS"]),
    ]
    # The compiler's own headers, and not the C compiler's: the two disagree
    # about what an atomic load of an `_Atomic` object is, and the
    # disagreement is an error rather than a warning. The C compiler's
    # headers belong to a compiler this one is not.
    try:
        resource = subprocess.check_output(
            cc + ["-print-resource-dir"], text=True
        ).strip()
        compiler_headers = str(Path(resource) / "include")
    except subprocess.CalledProcessError:
        compiler_headers = subprocess.check_output(
            cc + ["--target=" + tc["AETHER_TRIPLE"], "-print-file-name=include"],
            text=True,
        ).strip()
    libc = [
        "--target=" + tc["AETHER_TRIPLE"],
        *shlex.split(tc["AETHER_SYSTEM_CFLAGS"]),
        "-std=gnu11",
        "-D_GNU_SOURCE",
        "-O3",
        "-fno-builtin",
        "-fstack-protector-strong",
        "-fasynchronous-unwind-tables",
        "-ffreestanding",
        "-nostdinc",
        "-I" + str(ROOT / "sys/include"),
        "-I" + str(output),
        "-I" + str(ROOT / f"tests/arch/{args.arch}"),
        "-isystem",
        str(sysroot / "usr/include"),
        "-isystem",
        compiler_headers,
    ]

    def step(argv, timeout=300):
        command(argv, timeout=timeout, cwd=ROOT)

    def build(name):
        recipe = data["programs"][name]
        profile = recipe["profile"]
        objects = [Path(path.format(**context)) for path in recipe.get("objects", [])]
        for generator in recipe.get("generate", []):
            step(
                [
                    generator["tool"].format(**context),
                    *(argument.format(**context) for argument in generator["args"]),
                ], timeout=generator.get("timeout", 300)
            )
        sources = [source.format(**context) for source in recipe["sources"]]
        if profile == "native":
            sources.insert(0, f"sys/libsys/arch/{args.arch}/start.S")
        for index, source in enumerate(sources):
            source = Path(source)
            if not source.is_absolute():
                source = ROOT / source
            obj = output / f"{name}-{index}.o"
            flags = libc if profile in ("static", "shared") else native
            extra = [flag.format(**context) for flag in recipe.get("cflags", [])]
            if profile == "shared":
                extra += ["-fPIE"]
            step([*cc, *flags, *extra, "-MMD", "-MP", "-c", source, "-o", obj])
            objects.append(obj)
        elf = output / (name + ".elf")
        libraries = recipe.get("libraries", [])
        system = [sysroot / ("usr/lib/lib" + lib + ".a") for lib in libraries]
        common = ["-nostdlib", "--build-id=none"]
        if profile in ("native", "main"):
            linker = ROOT / (
                f"tests/arch/{args.arch}/user.ld"
                if profile == "main"
                else f"user/arch/{args.arch}/program.ld"
            )
            if profile == "main":
                system = [sysroot / "usr/lib/libsys.a"]
            step([*ld, *common, "-static", "-T", linker, "-o", elf, *objects, *system])
            if profile == "main":
                step(
                    [
                        *objcopy,
                        "-O",
                        "binary",
                        "--only-section=.text",
                        elf,
                        output / "main-text.bin",
                    ]
                )
        elif profile in ("startup", "interpreter"):
            flags = (
                ["-pie", "--dynamic-linker=/tests/interpreter.elf"]
                if profile == "startup"
                else ["-shared", "-Bsymbolic"]
            )
            step(
                [
                    *ld,
                    *common,
                    *flags,
                    "-z",
                    "max-page-size=4096",
                    "-e",
                    "_start",
                    "-o",
                    elf,
                    *objects,
                    *system,
                ]
            )
        else:
            libdir = sysroot / "usr/lib"
            crtdir = Path(tc["AETHER_CRT_DIR"])
            flags = [
                *common,
                "--eh-frame-hdr",
                "-z",
                "max-page-size=4096",
                "-z",
                "relro",
                "-e",
                "_start",
                "--sysroot=" + str(sysroot),
                "-L" + str(libdir),
            ]
            if not tc["AETHER_BUILTINS"]:
                raise ValueError("libc tests require target builtins")
            if profile == "shared":
                step(
                    [
                        *ld,
                        *flags,
                        "-pie",
                        "-z",
                        "now",
                        "--dynamic-linker=/lib/ld.so",
                        "-rpath",
                        "/usr/lib",
                        "-rpath-link",
                        libdir,
                        "-o",
                        elf,
                        libdir / "crt1.o",
                        libdir / "crti.o",
                        crtdir / "crtbeginS.o",
                        *objects,
                        *("-l" + lib for lib in libraries),
                        "-lc",
                        "-lm",
                        tc["AETHER_BUILTINS"],
                        crtdir / "crtendS.o",
                        libdir / "crtn.o",
                    ]
                )
            else:
                step(
                    [
                        *ld,
                        *flags,
                        "-static",
                        "-L" + str(sysroot / "lib"),
                        "-o",
                        elf,
                        libdir / "crt1.o",
                        libdir / "crti.o",
                        crtdir / "crtbeginT.o",
                        *objects,
                        "--start-group",
                        libdir / "libc.a",
                        libdir / "libc_nonshared.a",
                        *("-l" + lib for lib in libraries),
                        "-lm",
                        tc["AETHER_BUILTINS"],
                        Path(tc["AETHER_CRT_DIR"]) / "libgcc_eh.a",
                        "--end-group",
                        crtdir / "crtend.o",
                        libdir / "crtn.o",
                    ]
                )

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        list(pool.map(build, programs))


def run(args, checks):
    settings = inventory()["platforms"][args.arch]["native"]
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    sysroot = output / "sysroot"
    environment = dict(
        os.environ,
        AETHER_ARCH=args.arch,
        AETHER_BUILD=str(output / "objects"),
        AETHER_LIBDIR=str(sysroot / "usr/lib"),
        DESTDIR=str(sysroot),
        AETHER_BUILD_JOBS=str(args.jobs),
    )

    def step(*arguments, env=None):
        command(arguments, cwd=ROOT, env=env, timeout=args.build_timeout)

    if not args.no_build:
        for component in settings["components"]:
            step("user/tools/build-native.sh", component, env=environment)
        step(
            sys.executable,
            "tests/run.py",
            "build",
            "--arch",
            args.arch,
            "--output",
            output / "tests",
            "--sysroot",
            sysroot,
            *settings["programs"],
        )
    cases = load()
    return [
        execute(
            "native." + name,
            lambda name=name: run_native(
                name, args, output, sysroot, step, cases["native." + name], settings
            ),
            output / (name + ".log"),
        )
        for name in checks
    ]


def run_native(name, args, output, sysroot, step, case, settings):
    disk = output / (name + ".img")
    devices = list(case["qemu_extra"])
    if case.get("disk_spec"):
        prepare(case["disk_spec"], disk, {}, 4096)
        devices += [arg.format(disk=disk) for arg in settings["disk_device"]]
    image = output / (name + ".cpio")
    manifest = generate_image(case["image_name"], output / "scenarios" / name,
                              args.arch)
    step(
        sys.executable,
        "user/tools/mkimage.py",
        "initramfs",
        "--arch",
        args.arch,
        "--output",
        image,
        "--manifest",
        manifest,
        "--sysroot",
        sysroot,
        "--build-root",
        output,
    )
    context = dict(
        cpu=args.cpu, kernel=args.kernel.resolve(), image=image, cpus=args.cpus
    )
    flags = [arg.format(**context) for arg in settings["qemu"]]
    status = vm.main(
        [
            str(arg)
            for arg in (
                "--log",
                output / (name + ".log"),
                "--boot-command",
                "",
                "--smoke",
                "--cpus",
                args.cpus,
                "--expect",
                case["expect"],
                "--timeout",
                "60",
                "--",
                args.qemu,
                *flags,
                *devices,
            )
        ]
    )
    if status:
        raise RuntimeError(f"QEMU test failed; see {output / (name + '.log')}")
    if case.get("verify"):
        command(
            [sys.executable, *shlex.split(case["verify"]), disk],
            log=output / (name + ".verify.log"),
            cwd=ROOT,
        )


def debugfs(image, request):
    result = subprocess.run(
        ["debugfs", "-w", "-R", request, str(image)], capture_output=True, text=True
    )
    output = result.stdout + result.stderr
    if result.returncode or any(
        word in output
        for word in ("File not found", "No such file", "not found", "invalid", "error")
    ):
        raise RuntimeError(f"debugfs {request!r} failed: {output}")


def inject(image, destination, source, mode="0100755"):
    source = Path(source).resolve()
    if not source.is_file():
        raise ValueError(f"injection source does not exist: {source}")
    # Quote names for debugfs independently of shell quoting.
    if any(c in str(source) + destination for c in ('"', "\n", "\r")):
        raise ValueError("unsupported debugfs filename")
    debugfs(image, f'write "{source}" "{destination}"')
    debugfs(image, f'sif "{destination}" mode {mode}')


def size_bytes(value):
    value = str(value)
    suffix = value[-1].upper()
    units = {"K": 1024, "M": 1024**2, "G": 1024**3}
    return int(value[:-1]) * units[suffix] if suffix in units else int(value)


def prepare(spec, image, context, block_size=1024):
    image = Path(image)
    image.parent.mkdir(parents=True, exist_ok=True)
    if spec.get("copy"):
        source = spec["copy"].format(**context)
        subprocess.run(["cp", "--reflink=auto", source, str(image)], check=True)
        for directory in spec.get("directories", []):
            if any(c in directory for c in ('"', '\n', '\r')):
                raise ValueError("unsupported debugfs directory")
            debugfs(image, f'mkdir "{directory}"')
    else:
        with image.open("wb") as stream:
            stream.truncate(size_bytes(spec["size"].format(**context)))
        if spec.get("filesystem"):
            with tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                for directory in spec.get("directories", []):
                    relative = directory.lstrip("/")
                    if ".." in Path(relative).parts:
                        raise ValueError("disk directory escapes its root")
                    (root / relative).mkdir(parents=True, exist_ok=True)
                if spec.get("payload"):
                    (root / "payload").write_bytes(
                        bytes((i * 29 + 7) & 255 for i in range(400000))
                    )
                    (root / "link").symlink_to("payload")
                subprocess.run(
                    [
                        "mke2fs",
                        "-q",
                        "-F",
                        "-t",
                        spec["filesystem"],
                        "-b",
                        str(block_size),
                        "-I",
                        "256",
                        "-O",
                        "none,filetype,sparse_super,large_file",
                        "-d",
                        str(root),
                        str(image),
                    ],
                    check=True,
                )
    for entry in spec.get("inject", []):
        source = entry["source"].format(**context)
        inject(image, entry["destination"].format(**context), source,
               entry.get("mode", "0100755"))


def http_echo():
    request = bytearray()
    while b"\r\n\r\n" not in request:
        chunk = os.read(sys.stdin.fileno(), 4096)
        if not chunk:
            return 1
        request.extend(chunk)
        if len(request) > 65536:
            return 1
    body = b"aether curl response\n"
    sys.stdout.buffer.write(
        b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: "
        + str(len(body)).encode()
        + b"\r\nConnection: close\r\n\r\n"
        + body
    )
    sys.stdout.buffer.flush()
    return 0
