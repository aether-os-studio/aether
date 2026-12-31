import importlib.util
import io
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "user/tools"))

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))

import qemu
import mkimage
import run as runner
import suite as catalog
from qemu import EXCHANGES, REQUIRED, Console, command, execute, write
from package_tree import fingerprint, package_roots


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
                    self.assertIn("/sbin/init.elf", text, name)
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
        self.assertIn("check_sound_programs := sound", rules)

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
        self.assertIn("check_user-boot_expect :=", catalog.make_config())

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


class PackageImages(unittest.TestCase):
    def test_keyboard_belongs_to_one_session(self):
        images = mkimage.REPO_ROOT / "user/images"
        config = mkimage.kconfig.values_for("x86_64")
        config.update(TTY=True, BASH=True, DASH=False, CONSOLE=True)
        for graphical in (False, True):
            config.update(WESTON_AUTOSTART=graphical)
            for name in ("boot.conf", "init.conf"):
                commands = list(mkimage.template_lines(images / name, config, None))
                self.assertEqual("program /bin/bash --norc -i" in commands,
                                 not graphical)
                self.assertEqual(sum(c.startswith("program /bin/weston ")
                                     for c in commands), int(graphical))
            drivers = mkimage.template_lines(images / "drivers.conf", config, "block/0")
            tty, = (line for line in drivers if line.startswith("bind tty/"))
            self.assertEqual("on=input/" in tty, not graphical)
            self.assertIn("need=console/serial", tty)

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
            staged.chmod(0o755)
            subprocess.run([str(staged)], check=True)
            before = archive.read_bytes()
            mkimage.build_initramfs(entries, archive)
            self.assertEqual(archive.read_bytes(), before)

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
