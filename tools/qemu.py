"""Shared QEMU lifecycle and network backends."""

import argparse
import errno
import json
import math
import os
import re
import selectors
import signal
import socket
import subprocess
import sys
import tempfile
import termios
import time
import tty
from contextlib import contextmanager
from dataclasses import asdict, dataclass
from pathlib import Path


NETWORK_BACKENDS = ("user", "tap", "vhost")
TAP_INTERFACE = "aether-tap"
TAP_ADDRESS = "10.0.2.2"


class Process:
    def __init__(self, command, **options):
        self.child = subprocess.Popen(
            [str(arg) for arg in command],
            stdin=subprocess.PIPE,
            stdout=options.pop("stdout", subprocess.PIPE),
            stderr=subprocess.STDOUT,
            bufsize=0,
            start_new_session=True,
            **options,
        )

    def close(self):
        # Descendants can retain the pipe even after their parent exits.
        for sig, timeout in ((signal.SIGTERM, 3), (signal.SIGKILL, 3)):
            try:
                os.killpg(self.child.pid, sig)
            except ProcessLookupError:
                break
            try:
                self.child.wait(timeout=timeout)
                if sig == signal.SIGTERM:
                    continue
                break
            except subprocess.TimeoutExpired:
                continue
        self.child.wait()
        self.child.stdin.close()
        if self.child.stdout is not None:
            self.child.stdout.close()


@contextmanager
def service(spec, log, host="127.0.0.1"):
    if not spec:
        yield
        return
    address = (host, spec["port"])
    with socket.socket() as probe:
        probe.bind(address)
    with Path(log).open("wb") as output:
        owner = Process([part.format(host=host) for part in spec["command"]],
                        stdout=output)
        try:
            deadline = time.monotonic() + 10
            while True:
                if owner.child.poll() is not None:
                    raise RuntimeError(f"host service exited; see {log}")
                try:
                    with socket.create_connection(address, timeout=0.1):
                        break
                except OSError:
                    if time.monotonic() >= deadline:
                        raise RuntimeError(f"host service did not start; see {log}")
                    time.sleep(0.05)
            yield
            if owner.child.poll() is not None:
                raise RuntimeError(f"host service exited; see {log}")
        finally:
            owner.close()


def network_options(parser):
    parser.add_argument("--net-backend", choices=NETWORK_BACKENDS, default="user",
                        help="network backend for the guest")
    parser.add_argument("--netns", action="store_true", help=argparse.SUPPRESS)


def network_namespace(options, argv=None):
    if options.net_backend == "user" or options.netns:
        return
    arguments = list(sys.argv[1:] if argv is None else argv)
    separator = arguments.index("--") if "--" in arguments else len(arguments)
    arguments.insert(separator, "--netns")
    os.execvp("unshare", [
        "unshare", "--user", "--map-root-user", "--net",
        sys.executable, str(Path(sys.argv[0]).resolve()), *arguments,
    ])


def _netdev(arguments):
    matches = []
    for index, argument in enumerate(arguments):
        if argument == "-netdev":
            if index + 1 >= len(arguments):
                raise ValueError("QEMU -netdev is missing its backend")
            matches.append((index + 1, arguments[index + 1]))
        elif argument.startswith("-netdev="):
            matches.append((index, argument[len("-netdev="):]))
    if len(matches) != 1:
        raise ValueError("TAP requires exactly one QEMU -netdev backend")
    return matches[0]


def _tap_netdev(arguments, backend):
    index, value = _netdev(arguments)
    settings = value.split(",")
    if settings[0] != "user" or any(
        part.startswith(("guestfwd=", "hostfwd=")) for part in settings
    ):
        raise ValueError("TAP requires a user backend without port forwarding")
    identifiers = [part for part in settings[1:] if part.startswith("id=")]
    if len(identifiers) != 1:
        raise ValueError("QEMU network backend requires an id")
    replacement = (f"tap,{identifiers[0]},ifname={TAP_INTERFACE},script=no,"
                   f"downscript=no,vhost={'on' if backend == 'vhost' else 'off'}")
    result = list(arguments)
    if result[index].startswith("-netdev="):
        result[index] = "-netdev=" + replacement
    else:
        result[index] = replacement
    return result


def _network_setup():
    for command_ in (
        ["ip", "link", "set", "lo", "up"],
        ["ip", "tuntap", "add", "dev", TAP_INTERFACE, "mode", "tap"],
        ["ip", "addr", "add", f"{TAP_ADDRESS}/24", "dev", TAP_INTERFACE],
        ["ip", "link", "set", TAP_INTERFACE, "up"],
    ):
        try:
            subprocess.run(command_, check=True)
        except (FileNotFoundError, subprocess.CalledProcessError) as error:
            raise RuntimeError(f"network setup failed: {' '.join(command_)}") from error


def _network_cleanup():
    try:
        subprocess.run(
            ["ip", "link", "delete", TAP_INTERFACE],
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    except FileNotFoundError:
        pass


@contextmanager
def network(backend, arguments, log):
    if backend == "user":
        yield arguments, "127.0.0.1"
        return
    if backend not in NETWORK_BACKENDS:
        raise ValueError(f"unknown network backend {backend!r}")
    arguments = _tap_netdev(arguments, backend)
    log = Path(log)
    log.parent.mkdir(parents=True, exist_ok=True)
    owner = None
    try:
        _network_setup()
        with tempfile.TemporaryDirectory() as temporary, log.open("wb") as output:
            owner = Process([
                "dnsmasq", "--conf-file=/dev/null", "--no-daemon", "--port=0",
                f"--interface={TAP_INTERFACE}", "--bind-interfaces", "--user=root",
                "--dhcp-authoritative", "--no-ping",
                "--dhcp-range=10.0.2.15,10.0.2.30,255.255.255.0,1h",
                f"--dhcp-option=3,{TAP_ADDRESS}", "--dhcp-option=6",
                "--log-dhcp", "--log-facility=-", f"--dhcp-leasefile={temporary}/leases",
                f"--pid-file={temporary}/pid",
            ], stdout=output)
            deadline = time.monotonic() + 5
            while True:
                if owner.child.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"DHCP service did not start; see {log}")
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
                    try:
                        probe.bind((TAP_ADDRESS, 67))
                    except OSError as error:
                        if error.errno != errno.EADDRINUSE:
                            raise
                        break
                time.sleep(0.05)
            yield arguments, TAP_ADDRESS
            if owner.child.poll() is not None:
                raise RuntimeError(f"DHCP service exited; see {log}")
    finally:
        if owner is not None:
            owner.close()
        _network_cleanup()


def command(command, log=None, timeout=300, env=None, cwd=None):
    transcript = bytearray()
    owner = None
    selector = selectors.DefaultSelector()
    if log is not None:
        log = Path(log)
        log.parent.mkdir(parents=True, exist_ok=True)
    try:
        owner = Process(command, env=env, cwd=cwd)
        child = owner.child
        selector.register(child.stdout, selectors.EVENT_READ)
        deadline = time.monotonic() + timeout
        while selector.get_map():
            if time.monotonic() >= deadline:
                raise RuntimeError(f"command timed out after {timeout}s")
            for key, _ in selector.select(timeout=0.1):
                data = os.read(key.fileobj.fileno(), 65536)
                if not data:
                    selector.unregister(key.fileobj)
                    continue
                transcript.extend(data)
                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()
        status = child.wait(timeout=max(0.01, deadline - time.monotonic()))
        if status != 0:
            raise RuntimeError(f"command exited with status {status}")
    finally:
        selector.close()
        if owner is not None:
            owner.close()
        if log is not None:
            log.write_bytes(transcript)


@dataclass
class Result:
    name: str
    status: str
    duration: float = 0
    detail: str = ""
    log: str = ""


def execute(name, action, log=""):
    start = time.monotonic()
    try:
        action()
        result = Result(name, "PASS", log=str(log))
    except (OSError, RuntimeError, ValueError) as error:
        result = Result(name, "FAIL", detail=str(error), log=str(log))
    result.duration = time.monotonic() - start
    print_result(result)
    return result


def print_result(result):
    print(
        f"KTEST {result.status}: {result.name} ({result.duration:.3f}s)"
        + (f": {result.detail}" if result.detail else ""),
        flush=True,
    )


def write(path, results):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    document = {
        "results": [asdict(result) for result in results],
        "passed": sum(result.status == "PASS" for result in results),
        "failed": sum(result.status == "FAIL" for result in results),
        "skipped": sum(result.status == "SKIP" for result in results),
    }
    temporary = path.with_name(path.name + f".{os.getpid()}.tmp")
    temporary.write_text(json.dumps(document, indent=2) + "\n")
    temporary.replace(path)
    return document


EXCHANGES = [
    (b"aether# ", b"echo dash-$((6*7))\n"),
    (b"dash-42\n", b"echo file-$((50+5)) > /tmp/item; read x < /tmp/item; echo got-$x\n"),
    (b"got-file-55\n", b"echo pipe-$((3+4)) | /bin/dash -c 'read x; echo child-$x'\n"),
    (b"child-pipe-7\n", b"busybox echo busy-$((10+4))\n"),
    (b"busy-14\n", b"cat /tmp/item | wc -c | { read n; echo counted-$n; }\n"),
    (b"counted-8\n", b"mkdir -p /tmp/test/dir && echo data > /tmp/test/dir/a && cat /tmp/item > /tmp/test/b && ls -1 /tmp/test && rm -r /tmp/test && test ! -e /tmp/test && echo tree-$((3*9))\n"),
    (b"tree-27\n", b"bash --norc -c 'a=(12 15); [[ ${a[1]} = 15 ]] && echo bash-$((a[0]*a[1]))'\n"),
    (b"bash-180\n", b"echo from-dash | bash -c 'read -r item; echo ${item^^}'\n"),
    (b"FROM-DASH\n", b"PS1='bsh\\v> ' bash --noprofile --norc -i\n"),
    (b"bsh5.2> ", b"read -r -t 0.1 missing || echo timeout-$((7*11))\n"),
    (b"timeout-77\n", b"read -r reply; echo answered-$reply\n"),
    (b"echo answered-$reply\n", b"yes-31\n"),
    (b"answered-yes-31\n", b"exit 0\n"),
    (b"exit\n", b"echo native-$((81/9))-passed\n"),
]
REQUIRED = [
    b"dash-42\n",
    b"got-file-55\n",
    b"child-pipe-7\n",
    b"busy-14\n",
    b"counted-8\n",
    b"tree-27\n",
    b"bash-180\n",
    b"FROM-DASH\n",
    b"answered-yes-31\n",
    b"native-9-passed\n",
]


class Console:
    def __init__(self):
        self.sent = 0

    def advance(self, transcript, stdin):
        normalized = transcript.replace(b"\r\n", b"\n")
        if self.sent < len(EXCHANGES) and EXCHANGES[self.sent][0] in normalized:
            stdin.write(EXCHANGES[self.sent][1])
            self.sent += 1

    def verify(self, transcript):
        normalized = transcript.replace(b"\r\n", b"\n")
        if self.sent != len(EXCHANGES) or any(
            marker not in normalized for marker in REQUIRED
        ):
            raise RuntimeError(
                "console interaction did not complete all exchanges and assertions"
            )


def interrupt(signum, frame):
    raise KeyboardInterrupt


def qmp(address, *requests):
    """Send ordered requests over a temporary QMP connection."""
    client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    client.settimeout(20.0)
    try:
        for attempt in range(100):
            try:
                client.connect(address)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if attempt == 99:
                    raise
                time.sleep(0.1)
        # Consume the greeting before issuing requests.
        client.recv(65536)

        def exchange(request):
            client.sendall((json.dumps(request) + "\n").encode())
            pending = b""
            while True:
                while b"\n" in pending:
                    line, pending = pending.split(b"\n", 1)
                    if not line.strip():
                        continue
                    message = json.loads(line)
                    if "event" in message:
                        continue
                    if "error" in message:
                        raise RuntimeError(
                            f"QEMU refused {request['execute']}: {message['error']}"
                        )
                    return message
                chunk = client.recv(65536)
                if not chunk:
                    raise RuntimeError("QMP connection closed before replying")
                pending += chunk

        exchange({"execute": "qmp_capabilities"})
        return [exchange(request) for request in requests]
    finally:
        client.close()


class QmpActions:
    def __init__(self, actions):
        if not isinstance(actions, list):
            raise ValueError("QMP actions must be a list")
        for action in actions:
            if (not isinstance(action, dict)
                or not isinstance(action.get("after"), str) or not action["after"]
                or not isinstance(action.get("execute"), str) or not action["execute"]
                or not isinstance(action.get("arguments", {}), dict)
                or not isinstance(action.get("delay", 0), (int, float))
                or not math.isfinite(action.get("delay", 0)) or action.get("delay", 0) < 0):
                raise ValueError("invalid QMP action")
        self.actions = list(actions)
        self.due = None

    def advance(self, transcript, monitor, now):
        if not self.actions:
            return
        action = self.actions[0]
        if self.due is None and action["after"].encode() in transcript:
            self.due = now + action.get("delay", 0)
        if self.due is None or now < self.due:
            return
        qmp(monitor, {"execute": action["execute"], "arguments": action.get("arguments", {})})
        self.actions.pop(0)
        self.due = None


def cpu_list(value):
    try:
        cpus = [int(part) for part in value.split(",")]
    except ValueError as error:
        raise argparse.ArgumentTypeError(
            "expected comma-separated CPU numbers"
        ) from error
    if not cpus or min(cpus) < 0 or len(cpus) != len(set(cpus)):
        raise argparse.ArgumentTypeError("CPU numbers must be nonnegative and unique")
    return cpus


def pin_cpus(address, pid, vcpu_cpus, emulator_cpus):
    processors = qmp(address, {"execute": "query-cpus-fast"})[0]["return"]
    if {cpu["cpu-index"] for cpu in processors} != set(range(len(vcpu_cpus))):
        raise RuntimeError("QEMU vCPU inventory does not match requested affinity")
    vcpu_threads = {cpu["thread-id"] for cpu in processors}
    if emulator_cpus is not None:
        for task in Path(f"/proc/{pid}/task").iterdir():
            tid = int(task.name)
            if tid not in vcpu_threads:
                os.sched_setaffinity(tid, emulator_cpus)
                if os.sched_getaffinity(tid) != set(emulator_cpus):
                    raise RuntimeError("emulator thread affinity was not applied")
    mappings = []
    for cpu in sorted(processors, key=lambda item: item["cpu-index"]):
        host_cpu = vcpu_cpus[cpu["cpu-index"]]
        os.sched_setaffinity(cpu["thread-id"], {host_cpu})
        if os.sched_getaffinity(cpu["thread-id"]) != {host_cpu}:
            raise RuntimeError("vCPU affinity was not applied")
        mappings.append(
            {"vcpu": cpu["cpu-index"], "host_cpu": host_cpu, "thread": cpu["thread-id"]}
        )
    qmp(address, {"execute": "cont"})
    return {"vcpus": mappings, "emulator_cpus": sorted(os.sched_getaffinity(pid))}


def screendump(address, path):
    """Capture the QEMU display after the guest is ready."""
    qmp(address, {"execute": "screendump", "arguments": {"filename": path}})


def send_mouse(address, dx, dy, dw):
    """Inject relative motion; positive wheel values scroll up."""
    events = []
    if dx:
        events.append({"type": "rel", "data": {"axis": "x", "value": dx}})
    if dy:
        events.append({"type": "rel", "data": {"axis": "y", "value": dy}})
    for _ in range(abs(dw)):
        button = "wheel-up" if dw > 0 else "wheel-down"
        events.append({"type": "btn", "data": {"down": True, "button": button}})
        events.append({"type": "btn", "data": {"down": False, "button": button}})
    if events:
        qmp(address, {"execute": "input-send-event", "arguments": {"events": events}})


def send_key(address, key, hold=None):
    """Inject a key press and release; hold is in milliseconds."""
    arguments = {"keys": [{"type": "qcode", "data": key}]}
    if hold is not None:
        arguments["hold-time"] = hold
    qmp(address, {"execute": "send-key", "arguments": arguments})


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Drive a Makefile-provided QEMU serial command"
    )
    network_options(parser)
    parser.add_argument("--direct", action="store_true", help="run without serial automation")
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--boot-command", required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--test", action="store_true")
    mode.add_argument("--smoke", action="store_true")
    mode.add_argument(
        "--poweroff",
        action="store_true",
        help="assert the guest powered the machine off: QEMU must "
        "terminate by itself, with status zero, after printing "
        "the --expect marker",
    )
    parser.add_argument("--cpus", type=int, default=1)
    parser.add_argument(
        "--vcpu-cpus",
        type=cpu_list,
        help="pin each vCPU to the corresponding host CPU before boot",
    )
    parser.add_argument(
        "--emulator-cpus",
        type=cpu_list,
        help="host CPUs for QEMU's other threads; requires --vcpu-cpus",
    )
    parser.add_argument("--timeout", type=float, default=30)
    parser.add_argument("--qmp-actions", type=Path, help="ordered QMP actions triggered by console markers")
    parser.add_argument(
        "--expect", help="additional userspace readiness marker for smoke mode"
    )
    parser.add_argument(
        "--interactive",
        action="store_true",
        help="forward host input to the serial console",
    )
    parser.add_argument(
        "--console", action="store_true", help="run freestanding shell exchanges"
    )
    parser.add_argument(
        "--screendump",
        type=Path,
        help="save a picture of the machine's display here, "
        "once the guest has reached the marker",
    )
    parser.add_argument(
        "--sendkey",
        help="press and release this key on the machine's own "
        "keyboard, once, after --sendkey-after is seen",
    )
    parser.add_argument(
        "--sendkey-hold",
        type=int,
        metavar="MS",
        help="hold the key down this many milliseconds before "
        "releasing it, rather than QEMU's own tenth of a "
        "second: what makes the press and the release two "
        "moments with something between them",
    )
    parser.add_argument(
        "--mousemove",
        metavar="DX,DY",
        help="move the machine's pointing device by this much, "
        "once, at the same moment as --sendkey",
    )
    parser.add_argument(
        "--mousewheel",
        metavar="NOTCHES",
        type=int,
        help="turn the machine's wheel by this many notches, "
        "once, at the same moment as --sendkey; positive "
        "is away from the user",
    )
    parser.add_argument(
        "--sendkey-after",
        help="the console marker that says the guest is ready to be typed at",
    )
    parser.add_argument("command", nargs=argparse.REMAINDER)
    options = parser.parse_args(argv)
    if options.cpus < 1 or not math.isfinite(options.timeout) or options.timeout <= 0:
        parser.error("--cpus and --timeout must be positive")
    if options.vcpu_cpus is not None and len(options.vcpu_cpus) != options.cpus:
        parser.error("--vcpu-cpus must name one host CPU per vCPU")
    if options.emulator_cpus is not None and options.vcpu_cpus is None:
        parser.error("--emulator-cpus requires --vcpu-cpus")
    if options.vcpu_cpus is not None:
        allowed = os.sched_getaffinity(0)
        requested = set(options.vcpu_cpus) | set(options.emulator_cpus or [])
        if not requested <= allowed:
            parser.error("affinity names CPUs outside the runner's allowed CPU set")
        if set(options.vcpu_cpus) & set(options.emulator_cpus or []):
            parser.error("vCPU and emulator CPU sets must be disjoint")
    if options.expect and not (options.smoke or options.poweroff):
        parser.error("--expect requires --smoke or --poweroff")
    if options.poweroff and not options.expect:
        parser.error("--poweroff requires --expect")
    if options.screendump and not options.smoke:
        parser.error("--screendump requires --smoke")
    if (options.sendkey or options.mousemove or options.mousewheel) and not (
        (options.smoke or options.poweroff) and options.sendkey_after
    ):
        parser.error(
            "--sendkey/--mousemove/--mousewheel require --smoke or "
            "--poweroff and --sendkey-after"
        )
    if options.sendkey_after and not (
        options.sendkey or options.mousemove or options.mousewheel
    ):
        parser.error("--sendkey-after requires --sendkey, --mousemove or --mousewheel")
    mouse_delta = None
    if options.mousemove or options.mousewheel:
        dx = dy = 0
        if options.mousemove:
            try:
                dx, dy = (int(part) for part in options.mousemove.split(","))
            except ValueError:
                parser.error("--mousemove takes DX,DY")
        mouse_delta = (dx, dy, options.mousewheel or 0)
    command = options.command
    if command and command[0] == "--":
        command = command[1:]
    if not command:
        parser.error("provide the QEMU command after --")
    if options.direct and (options.test or options.smoke or options.poweroff
                           or options.vcpu_cpus is not None):
        parser.error("--direct cannot be combined with boot checks or CPU affinity")
    previous_terminate = signal.signal(signal.SIGTERM, interrupt)
    try:
        network_namespace(options, argv)
        with network(options.net_backend, command, str(options.log) + ".dhcp.log") as (
            command, _host,
        ):
            if options.direct:
                child = subprocess.Popen(command)
                try:
                    return child.wait()
                finally:
                    if child.poll() is None:
                        child.terminate()
                        try:
                            child.wait(timeout=3)
                        except subprocess.TimeoutExpired:
                            child.kill()
                            child.wait()
            return run(options, command, mouse_delta)
    except KeyboardInterrupt:
        return int(options.test or options.smoke or options.poweroff)
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        print(f"\nFAIL: {error}", file=sys.stderr)
        return 1
    finally:
        signal.signal(signal.SIGTERM, previous_terminate)


def run(options, command, mouse_delta):
    actions = QmpActions(json.loads(options.qmp_actions.read_text()) if options.qmp_actions else [])
    monitor = None
    if (
        options.screendump
        or options.sendkey
        or options.mousemove
        or options.mousewheel
        or options.vcpu_cpus is not None
        or options.qmp_actions
    ):
        monitor = str(options.log) + ".qmp"
        if os.path.lexists(monitor):
            if not Path(monitor).is_socket():
                raise RuntimeError(f"refusing to replace non-socket QMP path {monitor}")
            os.unlink(monitor)
        command = command + ["-qmp", f"unix:{monitor},server=on,wait=off"]
    if options.vcpu_cpus is not None:
        command = command + ["-S"]
    options.log.parent.mkdir(parents=True, exist_ok=True)
    owner = Process(command)
    process = owner.child
    selector = selectors.PollSelector()
    selector.register(process.stdout, selectors.EVENT_READ)
    transcript = bytearray()
    state = "booted" if not options.boot_command else "autoboot"
    deadline = time.monotonic() + options.timeout
    passed = False
    key_sent = False
    marker = re.compile(
        rb"KTEST SUMMARY: [1-9][0-9]* passed, 0 failed, "
        + str(options.cpus).encode()
        + rb" CPUs"
    )
    ready_marker = f"Aether: {options.cpus}/{options.cpus} CPUs online,".encode()
    ready_since = None
    terminal = None
    console = Console() if options.console else None
    previous_terminate = signal.signal(signal.SIGTERM, interrupt)
    try:
        if options.vcpu_cpus is not None:
            affinity = pin_cpus(
                monitor, process.pid, options.vcpu_cpus, options.emulator_cpus
            )
            record = ("QEMU AFFINITY: " + json.dumps(affinity) + "\n").encode()
            transcript.extend(record)
            sys.stdout.buffer.write(record)
            sys.stdout.buffer.flush()
        if options.interactive:
            if sys.stdin.isatty():
                terminal = termios.tcgetattr(sys.stdin.fileno())
                tty.setraw(sys.stdin.fileno())
            selector.register(sys.stdin, selectors.EVENT_READ)
        while True:
            if time.monotonic() > deadline and (
                options.test or options.smoke or options.poweroff or state != "booted"
            ):
                raise RuntimeError(f"boot timeout in state {state}")
            for key, _ in selector.select(timeout=0.2):
                data = os.read(key.fileobj.fileno(), 65536)
                if not data:
                    selector.unregister(key.fileobj)
                    break
                if key.fileobj is sys.stdin:
                    if state == "booted":
                        process.stdin.write(data)
                    continue
                transcript.extend(data)
                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()
            if (
                not key_sent
                and options.sendkey_after
                and options.sendkey_after.encode() in transcript
            ):
                if options.sendkey:
                    send_key(monitor, options.sendkey, options.sendkey_hold)
                if mouse_delta is not None:
                    send_mouse(monitor, *mouse_delta)
                key_sent = True
            if console is not None and state == "booted":
                console.advance(transcript, process.stdin)
            actions.advance(transcript, monitor, time.monotonic())
            if state == "autoboot" and b"Hit any key to stop autoboot" in transcript:
                process.stdin.write(b"\n")
                state = "prompt"
            if state in ("autoboot", "prompt") and b"=> " in transcript:
                process.stdin.write(options.boot_command.encode() + b"\n")
                state = "booted"
            if (
                b"unrecoverable kernel failure" in transcript
                or b"SELFTEST FAIL:" in transcript
                or b"KTEST FAIL:" in transcript
            ):
                raise RuntimeError("kernel reported a fatal failure")
            if options.smoke and b"Starting kernel ..." in transcript:
                kernel_start = transcript.find(b"Starting kernel ...")
                kernel_end = transcript.find(ready_marker, kernel_start)
                if kernel_end < 0:
                    kernel_end = len(transcript)
                if b"[ERROR]" in transcript[kernel_start:kernel_end]:
                    raise RuntimeError("startup reported an error")
            passed = marker.search(transcript) is not None
            if options.poweroff:
                passed = options.expect.encode() in transcript
            if options.smoke:
                if (
                    ready_marker in transcript
                    and ready_since is None
                    and (not options.expect or options.expect.encode() in transcript)
                    and not actions.actions
                ):
                    ready_since = time.monotonic()
                if ready_since is not None and time.monotonic() - ready_since >= 0.3:
                    kernel_start = transcript.find(b"Starting kernel ...")
                    if kernel_start < 0:
                        kernel_start = 0
                    kernel_output = transcript[
                        kernel_start : transcript.find(ready_marker, kernel_start)
                    ]
                    if (
                        b"[WARN]" in kernel_output
                        or b"[ERROR]" in kernel_output
                        or b"[DEBUG]" in kernel_output
                        or b"[TRACE]" in kernel_output
                        or b"SELFTEST" in kernel_output
                        or b"KTEST" in kernel_output
                    ):
                        raise RuntimeError(
                            "release kernel emitted unexpected diagnostics"
                        )
                    if options.screendump:
                        screendump(monitor, str(options.screendump))
                    passed = True
                    break
            if process.poll() is not None and process.stdout not in [
                key.fileobj for key in selector.get_map().values()
            ]:
                break
        if actions.actions:
            raise RuntimeError("QEMU exited before all QMP actions completed")
        if options.test and (not passed or process.returncode != 0):
            raise RuntimeError(
                f"QEMU exited without test success (status {process.returncode})"
            )
        if options.smoke and (not passed or process.poll() is not None):
            raise RuntimeError("release kernel did not remain running after startup")
        if console is not None:
            console.verify(transcript)
        if not (options.test or options.smoke or options.poweroff) and process.returncode:
            raise RuntimeError(f"QEMU exited with status {process.returncode}")
        # A shutdown marker alone does not prove the guest powered off.
        if options.poweroff:
            if process.poll() is None:
                raise RuntimeError("guest did not power off: QEMU is still running")
            if not passed:
                raise RuntimeError(f"guest exited without reaching {options.expect!r}")
            if process.returncode != 0:
                raise RuntimeError(
                    f"guest did not power off: QEMU exited with status {process.returncode}"
                )
            print(f"POWEROFF: QEMU exited on its own with status {process.returncode}")
    except KeyboardInterrupt:
        if options.test or options.smoke or options.poweroff:
            return 1
    except (OSError, RuntimeError) as error:
        print(f"\nFAIL: {error}", file=sys.stderr)
        return 1
    finally:
        signal.signal(signal.SIGTERM, previous_terminate)
        if terminal is not None:
            termios.tcsetattr(sys.stdin.fileno(), termios.TCSADRAIN, terminal)
        selector.close()
        owner.close()
        options.log.write_bytes(transcript)
        # The socket outlives the process that listened on it.
        if monitor is not None and os.path.exists(monitor):
            os.unlink(monitor)
    return 0


if __name__ == "__main__":
    sys.exit(main())
