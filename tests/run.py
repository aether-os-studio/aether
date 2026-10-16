#!/usr/bin/env python3
"""Single entry point for Aether tests: catalog, preparation, execution, report."""

import argparse
import os
import shlex
import signal
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))

import qemu
import suite as catalog
from qemu import Result, command, execute, print_result, write


def host_command(case, build):
    name = case["name"]
    if case.get("profile") == "tsan":
        return [build / "tests" / (name + "_tsan")]
    if "python" in case:
        return [sys.executable, catalog.ROOT / case["python"], case["class"]]
    return [build / "tests" / (name + "_test")]


def run_host(cases, build, timeout):
    results = []
    environment = dict(
        os.environ, ASAN_OPTIONS=os.environ.get("ASAN_OPTIONS", "detect_leaks=0")
    )
    for name, case in cases.items():
        log = build / "tests/logs" / (name + ".log")
        results.append(
            execute(
                name,
                lambda case=case, log=log: command(
                    host_command(case, build),
                    log=log,
                    timeout=timeout,
                    env=environment,
                    cwd=catalog.ROOT,
                ),
                log,
            )
        )
    return results


def finish(results, report):
    summary = write(report, results)
    print(
        f"KTEST SUMMARY: {summary['passed']} passed, {summary['failed']} failed, "
        f"{summary['skipped']} skipped; {report}",
        flush=True,
    )
    return int(summary["failed"] != 0)


def run_suite(args):
    selected = catalog.select(args.patterns or ["host", "kernel.boot"])
    build = (
        args.build.resolve()
        if args.build
        else catalog.ROOT / f"build/{args.arch}/release"
    )
    report = args.report or build / "tests/results.json"
    make = [
        "make",
        "--no-print-directory",
        "-s",
        f"-j{args.jobs}",
        f"ARCH={args.arch}",
        f"SMP={args.cpus}",
    ] + args.make_arg
    results = []
    hosts = {name: case for name, case in selected.items() if case["kind"] == "host"}
    if hosts:
        try:
            if not args.no_build:
                targets = [
                    str(
                        build
                        / "tests"
                        / (
                            case["name"]
                            + ("_tsan" if case.get("profile") == "tsan" else "_test")
                        )
                    )
                    for case in hosts.values()
                    if "sources" in case
                ]
                if targets:
                    command(
                        make + [f"BUILD={build}"] + targets,
                        timeout=args.build_timeout,
                        cwd=catalog.ROOT,
                    )
            results += run_host(hosts, build, args.timeout)
        except (OSError, RuntimeError) as error:
            for name in hosts:
                result = Result(name, "FAIL", detail=f"preparation failed: {error}")
                results.append(result)
                print_result(result)
    natives = {
        name: case for name, case in selected.items() if case["kind"] == "native"
    }
    platform = catalog.inventory()["platforms"][args.arch]
    if natives and platform.get("native"):
        settings = platform["native"]
        args.qemu = args.qemu or settings["emulator"]
        args.cpu = args.cpu or settings["cpu"]
        kernel_build = settings["kernel_build"].format(arch=args.arch)
        args.output = catalog.ROOT / settings["output"].format(arch=args.arch)
        args.kernel = catalog.ROOT / kernel_build / "Image"
        try:
            if not args.no_build:
                command(
                    make + ["WITH_USER=0", f"BUILD={kernel_build}", "kernel"],
                    timeout=args.build_timeout,
                    cwd=catalog.ROOT,
                )
            results += catalog.run(args, [case["name"] for case in natives.values()])
        except (OSError, RuntimeError) as error:
            for name in natives:
                result = Result(name, "FAIL", detail=f"preparation failed: {error}")
                results.append(result)
                print_result(result)
    for name, case in selected.items():
        if "architectures" in case and args.arch not in case["architectures"]:
            result = Result(name, "SKIP", detail=f"not supported on {args.arch}")
            results.append(result)
            print_result(result)
        elif case["kind"] in ("kernel", "check"):
            target = (
                "test-" + case["name"]
                if case["kind"] == "kernel"
                else "check-" + case["name"]
            )
            counts = args.cpu_counts or [args.cpus]
            modes = args.mmu_modes or [None]
            for cpus in counts:
                for mode in modes:
                    label = (
                        name
                        + (f"@{cpus}cpu" if args.cpu_counts else "")
                        + (f"@{mode}" if mode else "")
                    )
                    log = build / "tests/logs" / (label + ".log")
                    configuration = [f"SMP={cpus}"]
                    configuration.append(f"TEST_NETWORK={args.net_backend}")
                    if mode:
                        if (
                            mode not in platform.get("mmu_modes", [])
                            or case["kind"] != "kernel"
                        ):
                            raise ValueError(
                                f"MMU mode {mode} is not supported for {args.arch} {case['kind']} tests"
                            )
                        configuration += [
                            argument.format(arch=args.arch, mode=mode)
                            for argument in platform["mmu_arguments"]
                        ]
                    if args.no_build:
                        configuration.append("TEST_NO_BUILD=1")
                    results.append(
                        execute(
                            label,
                            lambda target=target, log=log, configuration=configuration: (
                                command(
                                    make + configuration + [target],
                                    log=log,
                                    timeout=args.build_timeout
                                    + float(case.get("timeout", 30)),
                                    cwd=catalog.ROOT,
                                )
                            ),
                            log,
                        )
                    )
    return finish(results, report)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    listing = modes.add_parser("list", help="list or filter registered tests")
    listing.add_argument("patterns", nargs="*")
    config = modes.add_parser(
        "config", help="generate Make build metadata from the catalog"
    )
    config.add_argument("--output", type=Path, required=True)
    suite = modes.add_parser("run", help="select, build and run registered tests")
    suite.add_argument("patterns", nargs="*")
    suite.add_argument(
        "--arch", default="x86_64", choices=tuple(catalog.inventory()["platforms"])
    )
    suite.add_argument("--cpus", type=int, default=4)
    suite.add_argument(
        "--cpu-counts", nargs="+", type=int, help="run a CPU-count matrix"
    )
    suite.add_argument(
        "--mmu-modes",
        nargs="+",
        choices=sorted(
            {
                mode
                for config in catalog.inventory()["platforms"].values()
                for mode in config.get("mmu_modes", [])
            }
        ),
    )
    suite.add_argument("--jobs", type=int, default=8)
    suite.add_argument("--build", type=Path)
    suite.add_argument("--report", type=Path)
    suite.add_argument("--timeout", type=float, default=120)
    suite.add_argument("--build-timeout", type=float, default=1800)
    suite.add_argument("--no-build", action="store_true")
    suite.add_argument(
        "--make-arg",
        action="append",
        default=[],
        help="one Make assignment, e.g. QEMU_EXTRA=-display none",
    )
    suite.add_argument("--qemu")
    suite.add_argument("--cpu")
    qemu.network_options(suite)
    host = modes.add_parser(
        "host", help="execute already-built host tests (Make adapter)"
    )
    host.add_argument("patterns", nargs="*", default=[])
    host.add_argument("--build", type=Path, required=True)
    host.add_argument("--timeout", type=float, default=120)
    host.add_argument("--report", type=Path)
    vm = modes.add_parser(
        "qemu", help="execute one prepared QEMU case (Make adapter)", add_help=False
    )
    vm.add_argument("--name", required=True)
    vm.add_argument("--log", type=Path, required=True)
    vm.add_argument("--report", type=Path)
    qemu.network_options(vm)
    vm.add_argument(
        "--verify", help="artifact verifier command, parsed without a shell"
    )
    build = modes.add_parser("build", help="build guest programs from the inventory")
    build.add_argument("programs", nargs="*")
    build.add_argument("--arch", default="x86_64")
    build.add_argument("--sysroot", type=Path, required=True)
    build.add_argument("--output", type=Path, required=True)
    build.add_argument("--jobs", type=int, default=8)
    image = modes.add_parser(
        "image", help="generate a scenario's boot configuration and manifest"
    )
    image.add_argument("name")
    image.add_argument(
        "--arch", choices=tuple(catalog.inventory()["platforms"]), default="x86_64"
    )
    image.add_argument("--output", type=Path, required=True)
    disk = modes.add_parser("disk", help="prepare a scenario's disk fixture")
    disk.add_argument("name")
    disk.add_argument("--arch", choices=tuple(catalog.inventory()["platforms"]),
                      default="x86_64")
    disk.add_argument("--image", type=Path, required=True)
    disk.add_argument("--rootfs", default="")
    disk.add_argument("--sysroot", default="")
    disk.add_argument("--output", default="")
    disk.add_argument(
        "--block-size", type=int, choices=(1024, 2048, 4096), default=1024
    )
    disk.add_argument("--bench-size", default="32M")
    verify = modes.add_parser(
        "verify", help="validate a guest artifact", add_help=False
    )
    verify.add_argument("name")
    modes.add_parser("http", help="serve the network fixture")
    args, remainder = parser.parse_known_args(argv)
    if args.mode not in ("qemu", "verify") and remainder:
        parser.error(f"unrecognized arguments: {' '.join(remainder)}")
    if hasattr(args, "timeout") and args.timeout <= 0:
        parser.error("--timeout must be positive")
    if args.mode == "run" and (
        args.cpus < 1 or args.jobs < 1 or args.build_timeout <= 0
    ):
        parser.error("--cpus, --jobs and --build-timeout must be positive")
    if (
        args.mode == "run"
        and args.cpu_counts
        and any(count < 1 for count in args.cpu_counts)
    ):
        parser.error("--cpu-counts must be positive")
    try:
        if args.mode == "build":
            if args.jobs < 1:
                raise ValueError("--jobs must be positive")
            catalog.build_programs(args)
            return 0
        if args.mode == "image":
            catalog.generate_image(args.name, args.output, args.arch)
            return 0
        if args.mode == "disk":
            case = catalog.inventory()["checks"].get(args.name)
            if case is None:
                raise ValueError(f"unknown disk scenario: {args.name}")
            if case.get("disk_spec"):
                catalog.prepare(
                    case["disk_spec"], args.image,
                    dict(vars(args), loader=catalog.inventory()["platforms"][args.arch]["loader"]),
                    args.block_size
                )
            return 0
        if args.mode == "http":
            return catalog.http_echo()
        if args.mode == "verify":
            from verify import main as verify_artifact

            return verify_artifact(args.name, remainder)
        if args.mode == "list":
            for name, case in catalog.select(args.patterns or ["*"]).items():
                print(f"{name:<30} {case['kind']}")
            return 0
        if args.mode == "config":
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(catalog.make_config())
            return 0
        if args.mode == "host":
            cases = catalog.select(args.patterns or ["host"])
            if any(case["kind"] != "host" for case in cases.values()):
                raise ValueError("host adapter only accepts host tests")
            return finish(
                run_host(cases, args.build.resolve(), args.timeout),
                args.report or args.build / "tests/host-results.json",
            )
        if args.mode == "qemu":
            case = catalog.load().get(args.name)
            if case is None:
                raise ValueError(f"unknown test {args.name!r}")
            qemu.network_namespace(args, argv)
            log = args.log

            def action():
                log.parent.mkdir(parents=True, exist_ok=True)
                with qemu.network(args.net_backend, remainder,
                                  str(log) + ".dhcp.log") as (arguments, host):
                    with qemu.service(case.get("server"), str(log) + ".server.log", host):
                        if qemu.main(["--log", str(log), *arguments]) != 0:
                            raise RuntimeError(f"QEMU failed; see {log}")
                if args.verify:
                    command(
                        shlex.split(args.verify),
                        log=str(log) + ".verify.log",
                        cwd=catalog.ROOT,
                    )

            result = execute(args.name, action, log)
            return finish([result], args.report or log.with_suffix(".result.json"))
        return run_suite(args)
    except (OSError, ValueError, RuntimeError) as error:
        print(f"KTEST ERROR: {error}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("KTEST ERROR: interrupted", file=sys.stderr)
        return 130


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, qemu.interrupt)
    sys.exit(main())
