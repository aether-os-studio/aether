import importlib.util
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from contextlib import redirect_stderr
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
from urllib.error import HTTPError

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "user/tools"))

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))

import qemu
import mkimage
import run as runner
import suite as catalog
from qemu import EXCHANGES, REQUIRED, Console, command, execute, write
from package_tree import (
    OWNERSHIP_FILE,
    fingerprint,
    image_path,
    merge_tree,
    package_roots,
    read_ownership,
    write_ownership,
)


class FrameworkTests(unittest.TestCase):
    def test_qmp_actions_wait_for_markers_and_delays(self):
        actions = qemu.QmpActions([
            {"after": "ready", "delay": 0.5, "execute": "device_add", "arguments": {"id": "usb"}},
            {"after": "attached", "execute": "device_del", "arguments": {"id": "usb"}},
        ])
        with patch.object(qemu, "qmp") as monitor:
            actions.advance(b"booting", "socket", 1)
            actions.advance(b"ready", "socket", 2)
            actions.advance(b"ready", "socket", 2.4)
            monitor.assert_not_called()
            actions.advance(b"ready", "socket", 2.5)
            self.assertEqual(monitor.call_count, 1)
            actions.advance(b"ready attached", "socket", 3)
            self.assertEqual(monitor.call_count, 2)
            self.assertEqual(actions.actions, [])
        for invalid in ({}, [None], [{"after": "ready", "execute": "x", "delay": -1}]):
            with self.assertRaises(ValueError):
                qemu.QmpActions(invalid)

    def test_affinity_inventory_checked_before_resuming(self):
        with patch.object(qemu, "qmp", return_value=[{"return": []}]) as monitor:
            with self.assertRaises(RuntimeError):
                qemu.pin_cpus("fixture", 1, [2], None)
            self.assertEqual(monitor.call_count, 1)

    def test_affinity_is_applied_before_resuming(self):
        processors = [
            {"cpu-index": 1, "thread-id": 102},
            {"cpu-index": 0, "thread-id": 101},
        ]

        def affinity(tid):
            return {3} if tid == 102 else {2} if tid == 101 else {6}

        with (
            patch.object(qemu, "qmp", return_value=[{"return": processors}]) as monitor,
            patch.object(qemu.os, "sched_setaffinity") as apply,
            patch.object(qemu.os, "sched_getaffinity", side_effect=affinity),
        ):
            result = qemu.pin_cpus("fixture", 100, [2, 3], None)
            self.assertEqual(apply.call_args_list[0].args, (101, {2}))
            self.assertEqual(apply.call_args_list[1].args, (102, {3}))
            self.assertEqual(monitor.call_args.args, ("fixture", {"execute": "cont"}))
            self.assertEqual(result["vcpus"][1]["host_cpu"], 3)

    def test_profiles_are_ordered_and_reject_cycles(self):
        profiles = {"base": ["bus", "dtb"], "console": ["@base", "console"]}
        self.assertEqual(
            catalog.expand(["@console", "session"], profiles),
            ["bus", "dtb", "console", "session"],
        )
        for values, definitions in [
            (["@missing"], {}),
            (["@loop"], {"loop": ["@loop"]}),
        ]:
            with self.assertRaises(ValueError):
                catalog.expand(values, definitions)

    def test_every_scenario_generates_boot_files(self):
        data = catalog.inventory()
        names = [
            name for name, case in data["checks"].items() if case.get("image_spec")
        ]
        names += list(data["images"])
        with tempfile.TemporaryDirectory() as temporary:
            for name in names:
                directory = Path(temporary) / name
                manifest = catalog.generate_image(name, directory)
                text = manifest.read_text()
                self.assertNotIn("@generated", text, name)
                spec = data["checks"].get(name, {}).get("image_spec", data["images"].get(name))
                if isinstance(spec, str):
                    spec = data["images"][spec]
                if "boot" in spec:
                    self.assertIn("file /etc/aether/boot.conf @repo/", text, name)
                    self.assertTrue((directory / "boot.conf").read_text().strip(), name)
                else:
                    self.assertIn("@repo/user/images/initramfs-root", text, name)
        self.assertTrue(
            all(
                name in data["programs"]
                for case in data["native"].values()
                for name in data["platforms"][case["architectures"][0]]["native"][
                    "programs"
                ]
            )
        )
        rules = catalog.make_config()
        for name in data["programs"]:
            self.assertIn(name, rules)
        self.assertIn("check_ipc-latency_programs := ipc-latency", rules)

    def test_shared_disk_fixture_and_verifiers(self):
        import suite as disk
        import verify

        with tempfile.TemporaryDirectory() as temporary:
            image = Path(temporary) / "test.raw"
            disk.prepare({"size": "1M"}, image, {})
            self.assertEqual(image.stat().st_size, 1024 * 1024)
            picture = Path(temporary) / "pixel.ppm"
            picture.write_bytes(b"P6\n1 1\n255\n\x00\x11\x22")
            self.assertEqual(verify.read_ppm(picture), (1, 1, b"\x00\x11\x22"))
            picture.write_bytes(b"P6\n1 1\n255\n")
            self.assertIsNone(verify.read_ppm(picture))
            self.assertEqual(verify.ext2_pattern(3), bytes([7, 36, 65]))
        self.assertEqual(
            set(verify.CHECKERS),
            {
                Path(case["verify"].split()[2]).name
                for case in catalog.inventory()["checks"].values()
                if case.get("verify")
            },
        )

    def test_merged_check_markers_are_required_in_order(self):
        import verify

        def check(log, *markers):
            arguments = ["--log", str(log)]
            for marker in markers:
                arguments += ["--marker", marker]
            with redirect_stderr(io.StringIO()):
                return verify.markers_main(arguments)

        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "guest.log"
            log.write_text("stage one\nstage two\n")
            self.assertEqual(check(log, "stage one", "stage two"), 0)
            self.assertEqual(check(log, "stage two", "stage one"), 1)
            self.assertEqual(check(log, "stage three"), 1)
            log.write_text("stage one\n[ERROR] init: a service died\n")
            self.assertEqual(check(log, "stage one"), 1)

    def test_plasma_audio_requires_three_recorded_stereo_tones(self):
        import struct
        import wave
        from contextlib import redirect_stdout
        import verify

        markers = ("systemd: Plasma desktop session ready\n"
                   "policy FIFO priority 88\n"
                   "systemd: PipeWire ALSA playback passed\n"
                   "Server Name: PulseAudio (on PipeWire 1.6)\n"
                   "policy FIFO priority 83\n"
                   "systemd: Pulse playback passed\n"
                   "plasma-audio: KDE volume feedback submitted\n"
                   "systemd: Plasma PipeWire audio passed\n")
        rate = 8000
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "guest.log"
            log.write_text(markers)
            recording = Path(temporary) / "audio.wav"

            def check(count=3, frequency=440, right=True, placeholder=False,
                      gap=0, length=1):
                tone = b"".join(struct.pack("<hh", value, value if right else 0)
                                for frame in range(rate)
                                for value in [500 if (frame * frequency * 2 // rate) & 1 else -500])
                tone = tone[:int(len(tone) * length)]
                middle = len(tone) // 8 * 4
                tone = tone[:middle] + b"\0" * (int(rate * gap) * 4) + tone[middle:]
                with wave.open(str(recording), "wb") as wav:
                    wav.setparams((2, 2, rate, 0, "NONE", "not compressed"))
                    wav.writeframes((tone + b"\0" * (rate * 4 // 2)) * count)
                if placeholder:
                    data = bytearray(recording.read_bytes())
                    data[4:8] = data[40:44] = b"\0" * 4
                    recording.write_bytes(data)
                with redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()):
                    return verify.pipewire_main(["--log", str(log), "--wav",
                                                 str(recording), "--plasma"])

            self.assertEqual(check(), 0)
            self.assertEqual(check(placeholder=True), 0)
            self.assertEqual(check(gap=0.08), 0)
            self.assertEqual(check(count=2), 1)
            self.assertEqual(check(right=False), 1)
            self.assertEqual(check(frequency=880), 1)
            self.assertEqual(check(length=0.5), 1)
            self.assertEqual(check(gap=0.4), 1)
            log.write_text(markers.replace("plasma-audio: KDE volume feedback submitted\n", ""))
            self.assertEqual(check(), 1)

    def test_merged_check_markers_can_be_unordered(self):
        import verify

        def check(log, *markers):
            arguments = ["--log", str(log), "--unordered"]
            for marker in markers:
                arguments += ["--marker", marker]
            with redirect_stderr(io.StringIO()):
                return verify.markers_main(arguments)

        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "guest.log"
            log.write_text("second\nfirst\nthird\n")
            self.assertEqual(check(log, "first", "second", "third"), 0)
            self.assertEqual(check(log, "first", "fourth"), 1)
            log.write_text("first\n[ERROR] init: a service died\n")
            self.assertEqual(check(log, "first"), 1)

    @unittest.skipUnless(
        shutil.which("mke2fs") and shutil.which("debugfs"),
        "host ext2 tools are unavailable",
    )
    def test_disk_overlay_preserves_the_source(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            original = directory / "base.img"
            overlay = directory / "overlay.img"
            payload = directory / "payload"
            payload.write_bytes(b"fixture bytes\n")
            catalog.prepare({"size": "8M", "filesystem": "ext2",
                             "directories": ["/etc"]}, original, {})
            before = original.read_bytes()
            catalog.prepare(
                {
                    "copy": str(original),
                    "inject": [
                        {
                            "source": str(payload),
                            "destination": "/etc/{name}",
                            "mode": "0100644",
                        }
                    ],
                },
                overlay,
                {"name": "fixture"},
            )
            self.assertEqual(original.read_bytes(), before)
            found = subprocess.run(
                ["debugfs", "-R", "cat /etc/fixture", str(overlay)],
                capture_output=True,
                check=True,
            )
            self.assertEqual(found.stdout, payload.read_bytes())

    def test_catalog_selection(self):
        cases = catalog.load()
        self.assertEqual(len(catalog.select(["host.fdt", "host.fdt"])), 1)
        self.assertTrue(
            all(
                name.startswith("native.entropy")
                for name in catalog.select(["native.entropy*"])
            )
        )
        self.assertEqual(
            cases["native.block"]["expect"], cases["check.block"]["expect"]
        )
        with self.assertRaises(ValueError):
            catalog.select(["does-not-exist"])
        with self.assertRaises(ValueError):
            catalog.select(["check.toolchain"])
        self.assertIn("check_libc_expect :=", catalog.make_config())

    def test_unknown_architecture_is_rejected(self):
        with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
            runner.main(["run", "host", "--arch", "mips"])
        self.assertEqual(error.exception.code, 2)

    def test_console_is_only_a_stimulus(self):
        console = Console()
        stdin = io.BytesIO()
        transcript = b""
        for marker, payload in EXCHANGES:
            transcript += marker.replace(b"\n", b"\r\n")
            console.advance(transcript, stdin)
        self.assertEqual(
            stdin.getvalue(), b"".join(payload for _, payload in EXCHANGES)
        )
        with self.assertRaises(RuntimeError):
            console.verify(transcript)
        console.verify(transcript + b"".join(REQUIRED))

    def test_command_timeout_and_exit(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "timeout.log"
            with self.assertRaises(RuntimeError):
                command(
                    [sys.executable, "-c", "import time; time.sleep(5)"],
                    log,
                    timeout=0.05,
                )
            self.assertTrue(log.exists())
            with self.assertRaises(RuntimeError):
                command([sys.executable, "-c", "raise SystemExit(7)"])

    def test_result_failure_not_hidden_by_verifier(self):
        def fail():
            raise RuntimeError("verifier failed")

        result = execute("fixture", fail)
        self.assertEqual(result.status, "FAIL")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "results.json"
            write(path, [result])
            self.assertEqual(json.loads(path.read_text())["failed"], 1)

    def guest(self, program, mode="--test", extra=()):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "guest.log"
            status = qemu.main(
                [
                    "--log",
                    str(log),
                    "--boot-command",
                    "",
                    mode,
                    "--cpus",
                    "1",
                    "--timeout",
                    "0.8",
                    *extra,
                    "--",
                    sys.executable,
                    "-u",
                    "-c",
                    program,
                ]
            )
            self.assertTrue(log.exists())
            return status, log.read_bytes()

    def test_guest_failure_even_after_success(self):
        status, log = self.guest(
            "print('KTEST SUMMARY: 7 passed, 0 failed, 1 CPUs'); print('KTEST FAIL: fixture')"
        )
        self.assertEqual(status, 1)
        self.assertIn(b"KTEST FAIL", log)

    def test_guest_complete_summary_required(self):
        status, _ = self.guest("print('KTEST SUMMARY: 7 passed, 0 failed, 1 CPUs')")
        self.assertEqual(status, 0)
        for output in (
            "KTEST PASS: a-case",
            "KTEST SUMMARY: 0 passed, 0 failed, 1 CPUs",
            "KTEST SUMMARY: 7 passed, 0 failed, 2 CPUs",
        ):
            status, _ = self.guest(f"print({output!r})")
            self.assertEqual(status, 1)

    def test_guest_poweroff_requires_marker_and_zero_exit(self):
        status, _ = self.guest(
            "print('finished')", "--poweroff", ("--expect", "finished")
        )
        self.assertEqual(status, 0)
        status, _ = self.guest(
            "print('finished'); raise SystemExit(7)",
            "--poweroff",
            ("--expect", "finished"),
        )
        self.assertEqual(status, 1)

    def test_guest_marker_without_poweroff_times_out(self):
        status, _ = self.guest(
            "import time; print('finished'); time.sleep(5)",
            "--poweroff",
            ("--expect", "finished"),
        )
        self.assertEqual(status, 1)

    def test_guest_smoke_requires_live_process(self):
        status, _ = self.guest("print('Aether: 1/1 CPUs online, fixture')", "--smoke")
        self.assertEqual(status, 1)
        status, _ = self.guest(
            "import time; print('Aether: 1/1 CPUs online, fixture'); time.sleep(5)",
            "--smoke",
        )
        self.assertEqual(status, 0)


spec = importlib.util.spec_from_file_location(
    "fetch_distro", Path(__file__).resolve().parents[2] / "user/tools/fetch-distro.py"
)
fetch_distro = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fetch_distro)


class PackageImages(unittest.TestCase):
    def test_package_404_refreshes_databases_once_and_restarts_resolution(self):
        def archive(files, mode):
            buffer = io.BytesIO()
            with tarfile.open(fileobj=buffer, mode=mode) as tar:
                for name, contents in files.items():
                    member = tarfile.TarInfo(name)
                    member.size = len(contents)
                    tar.addfile(member, io.BytesIO(contents))
            return buffer.getvalue()

        def database(packages):
            return archive({
                f'{name}-{version}/desc': (
                    f'%NAME%\n{name}\n\n%VERSION%\n{version}\n\n'
                    f'%FILENAME%\n{name}-{version}-1-x86_64.pkg.tar.zst\n\n'
                    f'%PROVIDES%\n{provides}\n'
                ).encode()
                for name, version, provides in packages
            }, 'w:gz')

        for runtime_mode in (False, True):
            for changed in (False, True):
                with (self.subTest(runtime=runtime_mode, changed=changed),
                      tempfile.TemporaryDirectory() as temporary):
                    base = Path(temporary)
                    cache, root, runtime = (base / name for name in ('cache', 'root', 'runtime'))
                    cache.mkdir()
                    core = database([('other', '1', '')])
                    old_extra = database([('app', '1', ''), ('lib', '1', 'libfixture.so')])
                    new_extra = database([('app', '2', ''), ('lib', '2', 'libfixture.so')])
                    old_app = archive({'usr/bin/old-app': b'old app'}, 'w:zst')
                    (cache / 'x86_64-core.db').write_bytes(core)
                    (cache / 'x86_64-extra.db').write_bytes(old_extra)
                    (cache / 'app-1-1-x86_64.pkg.tar.zst').write_bytes(old_app)
                    (cache / 'x86_64-extra.files').touch()
                    responses = {
                        'https://mirror.invalid/core/os/x86_64/core.db': core,
                        'https://mirror.invalid/extra/os/x86_64/extra.db': new_extra if changed else old_extra,
                    }
                    if changed:
                        origin = 'https://mirror.invalid/extra/os/x86_64'
                        responses[f'{origin}/app-2-1-x86_64.pkg.tar.zst'] = archive(
                            {'usr/bin/app': b'new app'}, 'w:zst')
                        archive_origin = 'https://archive.archlinux.org/packages/l/lib'
                        responses[f'{archive_origin}/lib-2-1-x86_64.pkg.tar.zst'] = archive(
                            {'usr/lib/libfixture.so.1': b'new library'}, 'w:zst')
                    else:
                        archive_origin = 'https://archive.archlinux.org/packages/l/lib'
                        responses[f'{archive_origin}/lib-1-1-x86_64.pkg.tar.zst'] = archive(
                            {'usr/lib/libfixture.so.1': b'old library'}, 'w:zst')
                    requests = []

                    def open_url(url, timeout):
                        requests.append(url)
                        if url not in responses:
                            raise HTTPError(url, 404, 'Not Found', {}, None)
                        return io.BytesIO(responses[url])

                    def needed(path, architecture=None):
                        return ['libfixture.so.1'] if path.name in ('old-app', 'app') else []

                    args = ['fetch-distro', '--root', str(root), '--cache', str(cache),
                            '--mirror', 'https://mirror.invalid']
                    if runtime_mode:
                        args += ['--runtime-root', str(runtime)]
                    with (patch.object(sys, 'argv', args + ['app']),
                          patch.object(fetch_distro, 'open_url', side_effect=open_url),
                          patch.object(fetch_distro.elf, 'needed', side_effect=needed)):
                        self.assertEqual(fetch_distro.main(), 0)
                    for repo in ('core', 'extra'):
                        self.assertEqual(requests.count(f'https://mirror.invalid/{repo}/os/x86_64/{repo}.db'), 1)
                    self.assertEqual([url.rsplit('/', 1)[1] for url in requests
                                      if url.startswith('https://archive.archlinux.org/')],
                                     [f'lib-{2 if changed else 1}-1-x86_64.pkg.tar.zst'])
                    self.assertEqual((cache / 'x86_64-extra.db').read_bytes(),
                                     new_extra if changed else old_extra)
                    self.assertEqual((cache / 'x86_64-extra.files').exists(), not changed)
                    for tree in (root, runtime) if runtime_mode else (root,):
                        self.assertEqual((tree / 'usr/bin/old-app').exists(), not changed)
                        self.assertEqual((tree / 'usr/bin/app').exists(), changed)
                        self.assertEqual((tree / 'usr/lib/libfixture.so.1').read_bytes(),
                                         b'new library' if changed else b'old library')

    def test_requested_virtual_provider_replaces_default(self):
        entries = [
            dict(name='app', depends=['message-bus'], provides=[]),
            dict(name='message-bus', depends=['broker'], provides=[]),
            dict(name='broker', depends=[], provides=['message-bus']),
            dict(name='daemon', depends=[], provides=['message-bus']),
        ]
        wanted = ['app', 'daemon']
        by_name, by_provide = fetch_distro.index(entries)
        dependencies = fetch_distro.dependency_index(by_name, by_provide, wanted)
        resolved, missing = fetch_distro.closure(wanted, by_name, dependencies)
        self.assertEqual([entry['name'] for entry in resolved], ['daemon', 'app'])
        self.assertEqual(missing, set())

    def test_incremental_packages_dependencies_upgrade_and_rollback(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            sdk, runtime, cache = (base / name for name in ('sdk', 'runtime', 'cache'))
            cache.mkdir()
            entries = {}

            def package(name, files, version='1', depends=(), provides=()):
                filename = f'{name}-{version}.pkg.tar.zst'
                with tarfile.open(cache / filename, 'w:zst') as archive:
                    for path, data in files.items():
                        info = tarfile.TarInfo(path)
                        if isinstance(data, str):
                            info.type, info.linkname = tarfile.SYMTYPE, data
                            archive.addfile(info)
                        else:
                            info.size = len(data)
                            archive.addfile(info, io.BytesIO(data))
                entries[name] = dict(name=name, version=version, filename=filename,
                                     sha256=None, repo='core', depends=list(depends),
                                     provides=list(provides))

            def install(*names):
                with (
                    patch.object(sys, 'argv', ['fetch-distro', '--root', str(sdk),
                                 '--runtime-root', str(runtime), '--cache', str(cache),
                                 '--repo', 'core', *names]),
                    patch.object(fetch_distro, 'fetch',
                                 side_effect=lambda url, cache, name, timeout: cache / name),
                    patch.object(fetch_distro, 'read_repo', return_value=list(entries.values())),
                ):
                    return fetch_distro.main()

            package('base', {'lib': 'usr/lib', 'usr/lib/shared': b'base',
                             'usr/lib/broker.service': b'broker unit'})
            package('helper', {'usr/lib/libhelper.so.1': b'helper'}, provides=['libhelper.so'])
            package('app', {'usr/bin/app': b'app', 'lib/shared': b'app',
                            'usr/lib/dbus.service': 'broker.service'}, depends=['base'])
            package('other', {'usr/bin/other': b'other'}, depends=['base'])
            def needed(path, architecture=None):
                return ['libhelper.so.1'] if path.name == 'app' else []

            with patch.object(fetch_distro.elf, 'needed', side_effect=needed):
                self.assertEqual(install('app'), 0)
            self.assertTrue((runtime / 'usr/lib/libhelper.so.1').exists())
            with (
                patch.object(fetch_distro, 'unpack', side_effect=AssertionError('unchanged archive')),
                patch.object(fetch_distro.elf, 'needed', side_effect=AssertionError('unchanged ELF')),
            ):
                self.assertEqual(install('app'), 0)
            with patch.object(fetch_distro.elf, 'needed', side_effect=needed):
                self.assertEqual(install('app', 'other'), 0)
            package('app', {'usr/bin/new-app': b'upgraded', 'lib/shared': b'new',
                            'usr/lib/dbus.service': b'daemon unit'}, version='2', depends=['base'])
            self.assertEqual(install('app', 'other'), 0)
            self.assertFalse((runtime / 'usr/bin/app').exists())
            self.assertFalse((runtime / 'usr/lib/libhelper.so.1').exists())
            self.assertEqual((runtime / 'usr/bin/new-app').read_bytes(), b'upgraded')
            for tree in (runtime, sdk):
                self.assertFalse((tree / 'usr/lib/dbus.service').is_symlink())
                self.assertEqual((tree / 'usr/lib/dbus.service').read_bytes(), b'daemon unit')
                self.assertEqual((tree / 'usr/lib/broker.service').read_bytes(), b'broker unit')

            # A legacy tree can record the new package while keeping the old link.
            records = fetch_distro.read_package_files(runtime)
            for record in records.values():
                del record['unpack_version']
            fetch_distro.write_package_files(runtime, records)
            service = runtime / 'usr/lib/dbus.service'
            service.unlink()
            service.symlink_to('broker.service')
            self.assertEqual(install('app', 'other'), 0)
            self.assertFalse(service.is_symlink())
            self.assertEqual(service.read_bytes(), b'daemon unit')
            self.assertEqual(install('other'), 0)
            self.assertEqual((runtime / 'usr/lib/shared').read_bytes(), b'base')
            before = (runtime / fetch_distro.FILES_FILE).read_bytes()
            package('broken', {'usr/bin/broken': b'broken'})
            entries['broken']['sha256'] = '0' * 64
            self.assertEqual(install('other', 'broken'), 1)
            self.assertEqual((runtime / fetch_distro.FILES_FILE).read_bytes(), before)
            self.assertFalse((runtime / 'usr/bin/broken').exists())
            with patch.object(fetch_distro, 'unpack', side_effect=RuntimeError('extraction failed')):
                with self.assertRaises(RuntimeError):
                    install('other', 'app')
            self.assertEqual((runtime / fetch_distro.FILES_FILE).read_bytes(), before)
            image = base / 'image'
            merge_tree(runtime, image)
            self.assertFalse((image / fetch_distro.FILES_FILE).exists())

    def test_aligned_archive_path_limits(self):
        import stat
        for position in range(0, 4096, 4):
            output = io.BytesIO(bytes(position))
            output.seek(position)
            mkimage.write_cpio_entry(output, "usr/lib/program", b"\x7fELFdata",
                                     stat.S_IFREG | 0o755, 7)
            data = output.getvalue()
            cursor = position
            while cursor < len(data):
                size = int(data[cursor + 54:cursor + 62], 16)
                name_size = int(data[cursor + 94:cursor + 102], 16)
                self.assertLessEqual(name_size, 4096)
                start = (cursor + 110 + name_size + 3) & ~3
                if size:
                    self.assertEqual(start % 4096, 0)
                    self.assertEqual(data[start:start + size], b"\x7fELFdata")
                cursor = (start + size + 3) & ~3

    def test_board_image_slot_bounds(self):
        spec = importlib.util.spec_from_file_location(
            "riscv_image", catalog.ROOT / "tools/riscv-image.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        kernel = bytearray(64)
        kernel[48:56] = b"RISCV\0\0\0"
        kernel[16:24] = (8192).to_bytes(8, "little")
        archive = b"070701" + bytes(4090)
        image = module.bundle(kernel, archive, 8192, 12288)
        self.assertEqual(image[8192:], archive)
        self.assertEqual(int.from_bytes(image[16:24], "little"), 12288)
        for offset, limit in ((4096, 12288), (8193, 16384), (8192, 12287)):
            with self.assertRaises(ValueError):
                module.bundle(kernel, archive, offset, limit)
        with self.assertRaises(ValueError):
            module.bundle(kernel, b"compressed", 8192, 16384)

    @unittest.skipUnless(
        shutil.which("cc") and shutil.which("llvm-strip") and shutil.which("readelf"),
        "host ELF tools are unavailable",
    )
    def test_initramfs_strips_only_staged_non_runtime_symbols(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            source, binary = base / "program.c", base / "program"
            source.write_text("int main(void) { return 0; }\n")
            subprocess.run(["cc", "-g", str(source), "-o", str(binary)], check=True)
            original = binary.read_bytes()
            original_needed = mkimage.elf.needed(binary)
            archive = base / "image.cpio"
            entries = [("file", "/bin/program", binary, 0o755),
                       ("link", "/bin/alias", "program", 0o777)]
            mkimage.build_initramfs(entries, archive)
            records, cursor = {}, 0
            data = archive.read_bytes()
            while cursor < len(data):
                self.assertEqual(data[cursor:cursor + 6], b"070701")
                header = [int(data[cursor + 6 + i * 8:cursor + 14 + i * 8], 16)
                          for i in range(13)]
                start = cursor + 110
                name = data[start:start + header[11] - 1].decode()
                while name.startswith("./"):
                    name = name[2:]
                start = (start + header[11] + 3) & ~3
                if name == "bin/program":
                    self.assertEqual(start % 4096, 0)
                records[name] = data[start:start + header[6]]
                cursor = (start + header[6] + 3) & ~3
                if name == "TRAILER!!!":
                    break
            self.assertEqual(binary.read_bytes(), original)
            self.assertLess(len(records["bin/program"]), len(original))
            self.assertEqual(records["bin/alias"], b"program")
            staged = base / "stripped"
            staged.write_bytes(records["bin/program"])
            sections = subprocess.check_output(["readelf", "-SW", str(staged)], text=True)
            self.assertNotIn(".debug_info", sections)
            self.assertNotIn(".symtab", sections)
            self.assertIn(".dynsym", sections)
            self.assertEqual(mkimage.elf.needed(staged), original_needed)
            staged.chmod(0o755)
            subprocess.run([str(staged)], check=True)
            before = archive.read_bytes()
            mkimage.build_initramfs(entries, archive)
            self.assertEqual(archive.read_bytes(), before)

    def test_architecture_loader_paths(self):
        repository = Path(__file__).resolve().parents[2]
        for arch, loader in mkimage.elf.INTERPRETERS.items():
            with self.subTest(arch=arch), tempfile.TemporaryDirectory() as temporary:
                base = Path(temporary)
                manifest = catalog.generate_image("libc-shared", base, arch)
                self.assertIn(loader, manifest.read_text())
                self.assertNotIn("{loader}", manifest.read_text())
                entries = mkimage.parse_manifest(
                    repository / "user/images/rootfs.list",
                    {"@repo": repository, "@sysroot": base}, arch,
                )
                self.assertIn(("link", "/usr/lib/ld.so", loader, 0o777), entries)

    def test_initramfs_check_uses_production_manifest(self):
        repository = Path(__file__).resolve().parents[2]
        with tempfile.TemporaryDirectory() as temporary:
            manifest = catalog.generate_image("initramfs", temporary, "riscv64")
            production = (repository / "user/images/initramfs.list").read_text()
            production = production.replace("{loader}", mkimage.elf.INTERPRETERS["riscv64"])
            self.assertTrue(manifest.read_text().startswith(production))
            self.assertIn("file /tests/boot-init", manifest.read_text())
            self.assertFalse((Path(temporary) / "boot.conf").exists())

    def test_distribution_repository_layouts(self):
        for arch, expected in (
            ("x86_64", "core/os/x86_64/core.db"),
            ("riscv64", "core/core.db"),
        ):
            options = SimpleNamespace(arch=arch, mirror="https://fixture.invalid/")
            self.assertEqual(
                fetch_distro.repository_url(options, "core", "core.db"),
                "https://fixture.invalid/" + expected,
            )

    def test_distribution_file_providers_accept_either_metadata_order(self):
        packages = {
            "bundle": ["opt/tool/lib/libdemo.so.1", "usr/lib/libbundle.so"],
            "libz": ["usr/lib/libdemo.so.1"],
            "liba": ["lib/libdemo.so.1", "usr/lib/private/libbundle.so"],
            "unknown": ["usr/lib/libmissing.so"],
        }
        entries = {name: {"name": name, "version": "1"}
                   for name in packages if name != "unknown"}
        records = []
        for name, filenames in packages.items():
            records.extend([
                (f"{name}-1/desc", f"%NAME%\n{name}\n\n%FILENAME%\n{name}.pkg.tar.zst\n"),
                (f"{name}-1/files", "%FILES%\n" + "\n".join(filenames)),
            ])
        records.extend([("bundle-0/desc", "%NAME%\nbundle\n\n%FILENAME%\nbundle.pkg.tar.zst\n"),
                        ("bundle-0/files", "%FILES%\nusr/lib/libobsolete.so.1"),
                        ("orphan/files", "usr/lib/liborphan.so"),
                        ("invalid/desc", "%VERSION%\n1\n"),
                        ("invalid/files", "usr/lib/libinvalid.so")])
        for order in (records, list(reversed(records)),
                      sorted(records, key=lambda item: item[0].rsplit('/', 1)[-1])):
            with self.subTest(order=order), tempfile.TemporaryDirectory() as temporary:
                path = Path(temporary) / "repository.files"
                with tarfile.open(path, "w:gz") as archive:
                    for name, text in order:
                        data = text.encode()
                        member = tarfile.TarInfo(name)
                        member.size = len(data)
                        archive.addfile(member, io.BytesIO(data))
                descriptions = fetch_distro.read_repo(path, "fixture")
                self.assertEqual({entry["name"] for entry in descriptions}, set(packages))
                self.assertTrue(all(entry["filename"] == entry["name"] + ".pkg.tar.zst"
                                    for entry in descriptions))
                self.assertEqual(fetch_distro.file_providers(path, entries), ({
                    "libdemo.so.1": entries["liba"],
                    "libbundle.so": entries["bundle"],
                }, True))

    @unittest.skipUnless(shutil.which("llvm-ar"), "host archive tool is unavailable")
    def test_busybox_repository_package(self):
        for arch, deb_arch in (("riscv64", "riscv64"), ("x86_64", "amd64")):
            package = fetch_distro.busybox_package(arch)
            self.assertTrue(package["filename"].endswith(f"_{deb_arch}.deb"))
            self.assertEqual(package["depends"], ["glibc"])
            self.assertEqual(len(package["sha256"]), 64)
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            payload = b"prebuilt busybox"
            with tarfile.open(base / "data.tar.xz", "w:xz") as archive:
                info = tarfile.TarInfo("./usr/bin/busybox")
                info.size, info.mode = len(payload), 0o755
                archive.addfile(info, io.BytesIO(payload))
            (base / "debian-binary").write_bytes(b"2.0\n")
            subprocess.run(["llvm-ar", "rc", str(base / "busybox.deb"),
                            str(base / "debian-binary"), str(base / "data.tar.xz")],
                           check=True)
            root = base / "root"
            root.mkdir()
            written = set()
            self.assertEqual(fetch_distro.unpack(base / "busybox.deb", root, written), [])
            binary = root / "usr/bin/busybox"
            self.assertEqual(binary.read_bytes(), payload)
            self.assertEqual(binary.stat().st_mode & 0o777, 0o755)
            self.assertIn("./usr/bin/busybox", written)

    @unittest.skipUnless(
        all(shutil.which(tool) for tool in ("trust", "openssl")),
        "host certificate tools are unavailable",
    )
    def test_tls_trust_uses_image_anchors_and_local_distrust(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            anchors = root / "usr/share/ca-certificates/trust-source/anchors"
            anchors.mkdir(parents=True)
            certificate = anchors / "test.pem"
            subprocess.run([
                "openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt",
                "ec_paramgen_curve:P-256", "-nodes", "-days", "1",
                "-subj", "/CN=Aether image trust test", "-keyout", str(root / "key"),
                "-out", str(certificate),
            ], check=True, capture_output=True)
            mkimage.extract_tls_trust(root)
            bundle = root / "etc/ca-certificates/extracted/tls-ca-bundle.pem"
            self.assertEqual(bundle.read_bytes(), certificate.read_bytes())
            blocked = root / "etc/ca-certificates/trust-source/blocklist"
            blocked.mkdir(parents=True)
            shutil.copyfile(certificate, blocked / "test.pem")
            mkimage.extract_tls_trust(root)
            self.assertNotIn(b"BEGIN CERTIFICATE", bundle.read_bytes())
            (blocked / "test.pem").unlink()
            certificate.unlink()
            mkimage.extract_tls_trust(root)
            self.assertNotIn(b"BEGIN CERTIFICATE", bundle.read_bytes())

    @unittest.skipUnless(
        shutil.which("glib-compile-schemas"), "host GSettings compiler is unavailable"
    )
    def test_merged_schemas_and_removed_package_cache(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            root = base / "image"
            directory = Path("usr/share/glib-2.0/schemas")
            for name in ("first", "second"):
                package = base / name
                (package / directory).mkdir(parents=True)
                (package / directory / f"{name}.gschema.xml").write_text(
                    f'<schemalist><schema id="org.aether.{name}" '
                    f'path="/org/aether/{name}/">'
                    '<key name="enabled" type="b"><default>true</default></key>'
                    "</schema></schemalist>"
                )
                merge_tree(package, root)
            mkimage.compile_schemas(root, "glib-compile-schemas")
            cache = root / directory / "gschemas.compiled"
            self.assertIn(b"org.aether.first", cache.read_bytes())
            self.assertIn(b"org.aether.second", cache.read_bytes())
            (root / directory / "second.gschema.xml").unlink()
            mkimage.compile_schemas(root, "glib-compile-schemas")
            self.assertIn(b"org.aether.first", cache.read_bytes())
            self.assertNotIn(b"org.aether.second", cache.read_bytes())
            (root / directory / "first.gschema.xml").unlink()
            mkimage.compile_schemas(root, "glib-compile-schemas")
            self.assertFalse(cache.exists())

    @unittest.skipUnless(
        shutil.which("systemd-sysusers") and shutil.which("journalctl"),
        "host systemd tools are unavailable",
    )
    def test_systemd_image_prepares_accounts_catalog_and_update_stamps(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for directory in ("etc", "usr/lib/systemd", "usr/lib/sysusers.d",
                              "usr/lib/systemd/catalog"):
                (root / directory).mkdir(parents=True, exist_ok=True)
            (root / "usr/lib/systemd/systemd").touch()
            for name, contents in {
                "passwd": "root:x:0:0:root:/root:/bin/sh\n",
                "group": "root:x:0:\n",
                "shadow": "root:!:0:0:99999:7:::\n",
                "gshadow": "root:!::\n",
            }.items():
                path = root / "etc" / name
                path.write_text(contents)
                path.chmod(0o600 if "shadow" in name else 0o644)
            (root / "usr/lib/sysusers.d/cache.conf").write_text(
                'u aether-cache 991 "Image Cache Test" / /bin/sh\n')
            catalog = root / "usr/lib/systemd/catalog/cache.catalog"
            identifier = "0123456789abcdef0123456789abcdef"
            catalog.write_text(f"-- {identifier}\nSubject: Image catalog test\n\nImage entry.\n")
            mkimage.prepare_systemd(root, "systemd-sysusers", "journalctl")
            self.assertIn("aether-cache:x:991:", (root / "etc/passwd").read_text())
            account = next(line.split(":") for line in (root / "etc/shadow").read_text().splitlines()
                           if line.startswith("aether-cache:"))
            self.assertTrue(account[1].startswith("!"))
            self.assertEqual(account[2], str(mkimage.EPOCH // 86400))
            self.assertIn("root:!:0:", (root / "etc/shadow").read_text())
            for name in ("shadow", "gshadow"):
                self.assertEqual((root / "etc" / name).stat().st_mode & 0o777, 0o600)
            database = root / "var/lib/systemd/catalog/database"
            self.assertTrue(database.read_bytes().startswith(b"RHHHKSLP"))
            self.assertIn(b"Subject: Image catalog test", database.read_bytes())
            for directory in ("etc", "var"):
                self.assertTrue((root / directory / ".updated").is_file())
            catalog.unlink()
            mkimage.prepare_systemd(root, "systemd-sysusers", "journalctl")
            self.assertFalse(database.exists())

    @unittest.skipUnless(shutil.which("systemd-hwdb"), "host hwdb compiler is unavailable")
    def test_hwdb_image_rules_override_and_remove_vendor_entries(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            vendor = root / "usr/lib/udev/hwdb.d"
            local = root / "etc/udev/hwdb.d"
            vendor.mkdir(parents=True)
            local.mkdir(parents=True)
            (vendor / "90-test.hwdb").write_text("aether:test*\n AETHER_TEST=vendor\n")
            mkimage.compile_hwdb(root, "systemd-hwdb")
            cache = root / "usr/lib/udev/hwdb.bin"
            self.assertIn(b"vendor", cache.read_bytes())
            (local / "90-test.hwdb").write_text("aether:test*\n AETHER_TEST=local\n")
            mkimage.compile_hwdb(root, "systemd-hwdb")
            self.assertIn(b"local", cache.read_bytes())
            self.assertNotIn(b"vendor", cache.read_bytes())
            (vendor / "90-test.hwdb").unlink()
            (local / "90-test.hwdb").unlink()
            mkimage.compile_hwdb(root, "systemd-hwdb")
            self.assertFalse(cache.exists())

    @unittest.skipUnless(
        shutil.which("update-mime-database"), "host MIME compiler is unavailable"
    )
    def test_merged_mime_types_and_removed_package_cache(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            root = base / "image"
            directory = Path("usr/share/mime")
            for name in ("first", "second"):
                package = base / name
                (package / directory / "packages").mkdir(parents=True)
                (package / directory / "packages" / f"{name}.xml").write_text(
                    '<?xml version="1.0" encoding="UTF-8"?>'
                    '<mime-info xmlns="http://www.freedesktop.org/standards/shared-mime-info">'
                    f'<mime-type type="application/x-aether-{name}">'
                    f"<comment>{name}</comment>"
                    f'<glob pattern="*.aether{name}"/>'
                    "</mime-type></mime-info>"
                )
                merge_tree(package, root)
            mkimage.compile_mime_database(root, "update-mime-database")
            globs = root / directory / "globs2"
            self.assertIn(b"application/x-aether-first", globs.read_bytes())
            self.assertIn(b"application/x-aether-second", globs.read_bytes())
            (root / directory / "packages" / "second.xml").unlink()
            mkimage.compile_mime_database(root, "update-mime-database")
            self.assertIn(b"application/x-aether-first", globs.read_bytes())
            self.assertNotIn(b"application/x-aether-second", globs.read_bytes())
            (root / directory / "packages" / "first.xml").unlink()
            mkimage.compile_mime_database(root, "update-mime-database")
            self.assertNotIn(b"application/x-aether-first", globs.read_bytes())

    @unittest.skipUnless(
        all(shutil.which(tool) for tool in ("mkfs.ext2", "debugfs", "e2fsck")),
        "ext2 image tools are unavailable",
    )
    def test_complete_rootfs_and_incremental_build(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            runtime = base / "runtime"
            (runtime / "usr/lib").mkdir(parents=True)
            helper = runtime / "usr/lib/helper"
            helper.write_bytes(b"execute-only helper")
            helper.chmod(0o4110)
            write_ownership(runtime, {"usr/lib/helper": [0, 81]})
            (runtime / "etc").mkdir()
            (runtime / "etc/package.conf").write_bytes(b"complete config")
            manifest = base / "rootfs.list"
            manifest.write_text("dir /tmp 1777\n")
            output = base / "rootfs.ext2"
            args = [
                "mkimage",
                "rootfs",
                "--manifest",
                str(manifest),
                "--sysroot",
                str(runtime),
                "--runtime-root",
                str(runtime),
                "--output",
                str(output),
                "--state",
                str(base / "state"),
                "--block-size",
                "4096",
                "--minimum-blocks",
                "512",
            ]
            with patch.object(sys, "argv", args):
                mkimage.main()
            result = subprocess.run(
                ["debugfs", "-R", "stat /usr/lib/helper", str(output)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertRegex(result.stdout, r"Mode:\s+04110")
            self.assertRegex(result.stdout, r"User:\s+0\s+Group:\s+81")
            result = subprocess.run(
                ["debugfs", "-R", "stat /" + OWNERSHIP_FILE, str(output)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("File not found", result.stderr)
            result = subprocess.run(
                ["debugfs", "-R", "cat /etc/package.conf", str(output)],
                check=True,
                capture_output=True,
            )
            self.assertEqual(result.stdout, b"complete config")
            before = output.stat().st_mtime_ns
            with (
                patch.object(sys, "argv", args),
                patch.object(
                    mkimage,
                    "build_rootfs",
                    side_effect=AssertionError("unnecessary rebuild"),
                ),
            ):
                mkimage.main()
            self.assertEqual(output.stat().st_mtime_ns, before)
            self.assertEqual(helper.stat().st_mode & 0o7777, 0o4110)
            (runtime / "etc/package.conf").write_bytes(b"changed config")
            with (
                patch.object(sys, "argv", args),
                patch.object(
                    mkimage, "build_rootfs", side_effect=RuntimeError("failed build")
                ),
            ):
                with self.assertRaises(RuntimeError):
                    mkimage.main()
            self.assertEqual(output.stat().st_mtime_ns, before)

    def test_undeclared_libraries_and_later_dependency_rounds(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            cache = base / "cache"
            cache.mkdir()
            packages = {
                "app": {"usr/bin/app": b"app"},
                "bundled": {"opt/bundled/lib/liboptional.so": b"private copy"},
                "helper": {
                    "usr/lib/libhelper.so": b"helper",
                    "usr/lib/liblate.so": b"late",
                },
                "optional": {"usr/lib/liboptional.so": b"optional"},
            }
            entries = []
            # The cached file index predates the packages selected in core.db.
            (cache / "x86_64-core.db").touch()
            with tarfile.open(cache / "x86_64-core.files", "w:gz"):
                pass
            current_files = base / "core.files"
            with tarfile.open(current_files, "w:gz") as database:
                for name, files in packages.items():
                    path = cache / (name + ".pkg.tar.zst")
                    with tarfile.open(path, "w:zst") as archive:
                        for filename, data in files.items():
                            info = tarfile.TarInfo(filename)
                            info.size = len(data)
                            archive.addfile(info, io.BytesIO(data))
                    entries.append(
                        {
                            "name": name,
                            "version": "1",
                            "filename": path.name,
                            "sha256": None,
                            "repo": "core",
                            "depends": [],
                            "provides": ["libhelper.so"] if name == "helper" else [],
                        }
                    )
                    for suffix, data in {
                        "desc": f"%NAME%\n{name}\n".encode(),
                        "files": (
                            "%FILES%\n"
                            + "\n".join(
                                filename
                                for filename in files
                                if not filename.endswith("/liblate.so")
                            )
                            + "\n"
                        ).encode(),
                    }.items():
                        info = tarfile.TarInfo(f"{name}-1/{suffix}")
                        info.size = len(data)
                        database.addfile(info, io.BytesIO(data))

            # liblate is resolved after libhelper introduces its package.
            def needed(path, architecture=None):
                return (
                    ["libhelper.so", "liblate.so", "liboptional.so"]
                    if path.name == "app"
                    else []
                )

            args = [
                "fetch-distro",
                "--root",
                str(base / "sdk"),
                "--runtime-root",
                str(base / "runtime"),
                "--cache",
                str(cache),
                "--repo",
                "core",
                "app",
            ]
            with (
                patch.object(sys, "argv", args),
                patch.object(
                    fetch_distro,
                    "open_url",
                    side_effect=lambda url, timeout: current_files.open("rb"),
                ) as download,
                patch.object(fetch_distro, "read_repo", return_value=entries),
                patch.object(fetch_distro.elf, "needed", side_effect=needed),
            ):
                self.assertEqual(fetch_distro.main(), 0)
            download.assert_called_once_with(fetch_distro.repository_url(
                SimpleNamespace(arch="x86_64", mirror=None), "core", "core.files"), 60)
            self.assertEqual((cache / "x86_64-core.files").read_bytes(), current_files.read_bytes())
            self.assertTrue((base / "runtime/usr/lib/liboptional.so").exists())
            self.assertTrue((base / "runtime/usr/lib/liblate.so").exists())
            self.assertFalse((base / "runtime/opt/bundled").exists())

    def test_complete_install_and_removal(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            sdk, runtime, cache = [base / name for name in ("sdk", "runtime", "cache")]
            (sdk / "usr/lib").mkdir(parents=True)
            (sdk / "usr/lib/libc.so.6").write_bytes(b"Aether libc")
            cache.mkdir()
            packages = {
                "resources": {
                    "usr/share/terminfo/x/xterm": b"terminfo",
                    "usr/share/fixture/": b"",
                    "usr/share/fixture-wallpapers/sky.png": b"wallpaper",
                },
                "one": {
                    "usr/bin/one": b"program",
                    "etc/one.conf": b"config",
                    "usr/share/fixture/one": b"private data",
                    "usr/lib/helper": b"helper",
                    "usr/lib/libc.so.6": b"foreign libc",
                },
                "two": {"usr/bin/two": b"program two"},
            }
            entries = []
            for name, files in packages.items():
                path = cache / (name + ".pkg.tar.zst")
                with tarfile.open(path, "w:zst") as archive:
                    for filename, data in files.items():
                        info = tarfile.TarInfo(filename)
                        info.size, info.mode = len(data), 0o644
                        if filename.endswith("/"):
                            info.type = tarfile.DIRTYPE
                            info.uid, info.gid, info.mode = 81, 81, 0o2770
                        if filename == "usr/lib/helper":
                            info.uid, info.gid, info.mode = 0, 81, 0o4110
                        archive.addfile(info, io.BytesIO(data))
                entries.append(
                    {
                        "name": name,
                        "version": "1",
                        "filename": path.name,
                        "sha256": None,
                        "repo": "core",
                        "provides": [],
                        "depends": [] if name == "resources" else ["resources"],
                    }
                )

            def install(name):
                args = [
                    "fetch-distro",
                    "--root",
                    str(sdk),
                    "--runtime-root",
                    str(runtime),
                    "--cache",
                    str(cache),
                    "--repo",
                    "core",
                    name,
                ]
                with (
                    patch.object(sys, "argv", args),
                    patch.object(
                        fetch_distro,
                        "fetch",
                        side_effect=lambda url, cache, name, timeout: cache / name,
                    ),
                    patch.object(fetch_distro, "read_repo", return_value=entries),
                ):
                    return fetch_distro.main()

            self.assertEqual(install("one"), 0)
            self.assertEqual((runtime / "etc/one.conf").read_bytes(), b"config")
            self.assertEqual(
                (runtime / "usr/share/terminfo/x/xterm").read_bytes(), b"terminfo"
            )
            self.assertEqual(
                (runtime / "usr/share/fixture-wallpapers/sky.png").read_bytes(),
                b"wallpaper",
            )
            self.assertEqual((sdk / "usr/lib/libc.so.6").read_bytes(), b"Aether libc")
            self.assertFalse((runtime / "usr/lib/libc.so.6").exists())
            self.assertEqual(
                read_ownership(runtime),
                {"usr/lib/helper": [0, 81], "usr/share/fixture": [81, 81]},
            )
            self.assertEqual(
                (runtime / "usr/lib/helper").stat().st_mode & 0o7777, 0o4110
            )
            self.assertEqual(
                (runtime / "usr/share/fixture").stat().st_mode & 0o7777, 0o2770
            )
            self.assertEqual(install("two"), 0)
            self.assertEqual(read_ownership(runtime), {"usr/share/fixture": [81, 81]})
            self.assertFalse((runtime / "usr/bin/one").exists())
            self.assertFalse((runtime / "etc/one.conf").exists())
            self.assertTrue((sdk / "usr/bin/one").exists())
            self.assertTrue((runtime / "usr/bin/two").exists())
            self.assertTrue((runtime / "usr/share/terminfo/x/xterm").exists())
            before = (runtime / ".distro-packages").read_bytes()
            with (
                patch.object(fetch_distro, "install", return_value=1),
                patch.object(
                    sys,
                    "argv",
                    [
                        "fetch-distro",
                        "--root",
                        str(sdk),
                        "--runtime-root",
                        str(runtime),
                        "missing",
                    ],
                ),
            ):
                self.assertEqual(fetch_distro.main(), 1)
            self.assertEqual((runtime / ".distro-packages").read_bytes(), before)

    def test_native_merge_and_guest_symlinks(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            runtime, native, image = [
                base / name for name in ("runtime", "native", "image")
            ]
            (runtime / "usr/lib").mkdir(parents=True)
            (runtime / "lib").symlink_to("/usr/lib")
            (runtime / "lib64").symlink_to("usr/lib")
            (runtime / "usr/lib64").symlink_to("lib")
            (native / "lib").mkdir(parents=True)
            (native / "lib/ld-linux-x86-64.so.2").write_bytes(b"native loader")
            (runtime / "usr/lib/helper").write_bytes(b"old helper")
            write_ownership(runtime, {"usr/lib/helper": [81, 81]})
            helper = native / "lib/helper"
            helper.write_bytes(b"execute-only helper")
            helper.chmod(0o4510)
            image.mkdir()
            self.assertEqual(image_path(image, "//"), image)
            self.assertEqual(image_path(image, "//usr/lib"), image / "usr/lib")
            ownership = {}
            merge_tree(runtime, image, ownership=ownership)
            self.assertEqual(ownership[image / "usr/lib/helper"], [81, 81])
            merge_tree(native, image, ownership=ownership)
            self.assertEqual(ownership[image / "usr/lib/helper"], (0, 0))
            self.assertEqual(
                (image / "usr/lib/helper").read_bytes(), b"execute-only helper"
            )
            self.assertEqual(os.readlink(image / "lib"), "/usr/lib")
            self.assertEqual(helper.stat().st_mode & 0o7777, 0o4510)
            self.assertEqual((image / "usr/lib/helper").stat().st_mode & 0o7777, 0o4510)
            repository = Path(__file__).resolve().parents[2]
            entries = mkimage.parse_manifest(
                repository / "user/images/rootfs.list",
                {"@repo": repository, "@sysroot": native},
            )
            aliases = [
                entry for entry in entries if entry[0] == "link" and "ld" in entry[1]
            ]
            mkimage.stage(aliases, image)
            for name in ("/lib64/ld-linux-x86-64.so.2", "/usr/lib/ld.so"):
                loader = image_path(image, name, follow_last=True)
                self.assertEqual(loader.read_bytes(), b"native loader")
            (image / "escape").symlink_to("../../outside")
            with self.assertRaises(ValueError):
                image_path(image, "escape/file")

    def test_current_packages_and_incremental_signature(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            for name in ("current", "removed"):
                (base / name).mkdir()
                (base / name / "file").write_text(name)
            software = base / "software.list"
            software.write_text("current\n")
            roots = package_roots(base, software)
            self.assertEqual(roots, [base / "current"])
            first = fingerprint([], roots, b"settings")
            self.assertEqual(first, fingerprint([], roots, b"settings"))
            (roots[0] / "file").write_text("changed")
            self.assertNotEqual(first, fingerprint([], roots, b"settings"))
            software.write_text("../removed\n")
            with self.assertRaises(ValueError):
                package_roots(base, software)


if __name__ == "__main__":
    unittest.main()
