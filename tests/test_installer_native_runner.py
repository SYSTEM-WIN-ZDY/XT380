# SPDX-License-Identifier: Apache-2.0
"""Pure Python checks of actual runner predicates and stdio QMP transport.

The transport child is a Python protocol fake, never QEMU. No guest, C/C++
compiler, build graph, image formatter or production artifact is invoked.
"""
import concurrent.futures
import contextlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock


HERE = Path(__file__).resolve().parent
RUNNER_PATH = HERE / "run_installer_native_qemu.py"
SPEC = importlib.util.spec_from_file_location("installer_native_runner_under_test", RUNNER_PATH)
RUNNER = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = RUNNER
SPEC.loader.exec_module(RUNNER)
with mock.patch.dict(sys.modules, {"run_installer_native_qemu": RUNNER}):
    USB = RUNNER.imported("installer_usb_runner_under_test", HERE / "run_installer_usb_qemu.py")


class Pending(Exception):
    """The real predicate has not admitted the next step."""


def one_attempt(_case, predicate, _timeout, label):
    result = predicate()
    if not result:
        raise Pending(label)
    return result


def ready_log(native_pid=1, graphics_pid=1):
    return ("installer: root publication result=0 entries=97 published=1\n"
            "Creating User Process. Process Name: installer\n"
            f"installer: native user launch result={native_pid}\n"
            f"graphics: installer launch result={graphics_pid}\n")


FAKE_QMP = r'''# Original host protocol fake; this is not a virtual machine.
import json
from pathlib import Path
import sys

def output(value):
    print(json.dumps(value), flush=True)

output({"QMP": {"version": {"qemu": {"major": 0}}, "capabilities": []}})
for line in sys.stdin.buffer:
    value = json.loads(line)
    identity = value["id"]
    if value["execute"] == "qmp_capabilities":
        output({"return": {}, "id": identity})
        continue
    assert value["execute"] == "human-monitor-command"
    command = value["arguments"]["command-line"]
    if command == "error":
        output({"error": {"class": "GenericError", "desc": "controlled error"}, "id": identity})
        continue
    if command == "crash":
        sys.exit(7)
    if command.startswith("screendump "):
        pixels = bytearray(bytes.fromhex("f7fbff") * (1024 * 700))
        for x in range(44, 66):
            pixels[(152 * 1024 + x) * 3:(152 * 1024 + x) * 3 + 3] = bytes.fromhex("1ead63")
        Path(command.split(" ", 1)[1]).write_bytes(b"P6\n1024 700\n255\n" + pixels)
    if command in ("guest-shutdown", "quit"):
        output({"event": "SHUTDOWN", "data": {"guest": command == "guest-shutdown",
                "reason": "guest-shutdown" if command == "guest-shutdown" else "host-qmp-quit"}})
        output({"return": "", "id": identity})
        break
    output({"event": "HOST_FAKE_COMMAND", "data": {"command": command}})
    result = "x" * 131072 if command == "large-reply" else command + ' response\n"quoted"'
    output({"return": result, "id": identity})
'''


def host_supervisor(work, fake):
    # Replace only the executable boundary. Actual supervise(), pipe parsing,
    # file mailbox, event collection and child-exit capture remain in use.
    RUNNER.qemu_command = lambda *_arguments: [sys.executable, "-u", str(fake)]
    RUNNER.supervise(work, "ahci")


class InstallerNativeRunnerTests(unittest.TestCase):
    def test_usb_accelerator_selection_reaches_preparation(self):
        for options, expected in (([], "tcg"), (["--accel", "tcg"], "tcg"), (["--accel", "kvm"], "kvm")):
            argv = ["usb", "--modes", "optical", "--work", str(self.work), *options]
            with self.subTest(options=options), mock.patch.object(sys, "argv", argv), \
                    mock.patch.object(USB, "freeze_inputs", return_value=(self.work / "source.iso", {})), \
                    mock.patch.object(RUNNER, "imported"), mock.patch.object(RUNNER, "encoder"), \
                    mock.patch.object(RUNNER, "prepare", side_effect=Pending) as prepare, \
                    self.assertRaises(Pending):
                USB.main()
            self.assertEqual(prepare.call_args.args[0].accel, expected)

    def test_kvm_uses_host_cpu_and_old_plans_keep_tcg(self):
        for installed in (False, True):
            with self.subTest(installed=installed):
                plan = {"boot_installed": installed, "partitioned": True}
                legacy = RUNNER.qemu_command(self.case, plan, "ahci")
                self.assertEqual(legacy[3:7], ["-accel", "tcg", "-cpu", "max"])
                self.assertEqual(legacy, RUNNER.qemu_command(self.case, dict(plan, accel="tcg"), "ahci"))
                kvm = RUNNER.qemu_command(self.case, dict(plan, accel="kvm", cpu="max"), "ahci")
                self.assertEqual(kvm[3:7], ["-accel", "kvm", "-cpu", "host"])
                self.assertEqual(kvm[7:], legacy[7:])
                with self.assertRaisesRegex(ValueError, "accelerator"):
                    RUNNER.qemu_command(self.case, dict(plan, accel="other"), "ahci")

    def test_cold_boot_clones_acceleration_and_firmware(self):
        source = self.work / "nvme"
        source.mkdir()
        for name in ("offline-result.json", "firmware.fd", "source.iso"):
            (source / name).touch()
        (self.work / "manifest.json").write_text("[]")
        plan = {"accel": "kvm", "cpu": "host", "partitioned": True,
                "cases": [{"bus": "nvme", "source_iso": str(source / "source.iso")}]}
        esp = {"type": str(RUNNER.images.ESP_TYPE_GUID), "offset": 1048576}
        # Stop at launch after cold_boot has persisted the cloned plan.
        with mock.patch.object(RUNNER, "run"), mock.patch.object(RUNNER.checks.base, "gpt", return_value=(None, [esp])), \
                mock.patch.object(RUNNER, "launch", side_effect=Pending), self.assertRaises(Pending):
            RUNNER.cold_boot(self.work, plan, "nvme", 1)
        destination = self.work / "installed-boot"
        saved = json.loads((destination / "plan.json").read_text())
        self.assertEqual((saved["accel"], saved["cpu"], saved["installed_bus"]), ("kvm", "host", "nvme"))
        self.assertTrue(saved["boot_installed"] and (destination / "ahci/firmware.fd").exists())

    def test_installed_nvme_boot_keeps_the_target_transport(self):
        plan = {"boot_installed": True, "installed_bus": "nvme", "boot_entry_only": True,
                "inputs": {"bios": {"path": "/tmp/ovmf.fd"}}}
        command = RUNNER.qemu_command(Path("/tmp/installed-nvme"), plan, "ahci")
        self.assertIn("nvme,drive=target,serial=XJ380-NATIVE-GUI", command)
        self.assertFalse(any(arg.startswith("ide-hd,") for arg in command))

    def test_usb_sources_are_writable_clones_and_optical_source_stays_read_only(self):
        for transport in ("optical", "usb", "usb2", "usb-hub"):
            with self.subTest(transport=transport):
                plan = {"source_transport": transport, "inputs": {"bios": {"path": "/tmp/ovmf.fd"}}}
                command = RUNNER.qemu_command(Path("/tmp/usb-installer"), plan, "ahci")
                source = next(arg for arg in command if arg.startswith("if=none,id=source,"))
                if transport == "optical":
                    self.assertIn("media=cdrom,readonly=on", source)
                else:
                    self.assertIn("readonly=off", source)
                    self.assertNotIn("media=cdrom", source)
                    self.assertTrue(any("usb-storage,id=installer-source" in arg for arg in command))
                    self.assertEqual(any("usb-hub,id=sourcehub" in arg for arg in command), transport == "usb-hub")

    def test_cpu_selection_applies_to_installer_and_installed_boot(self):
        for installed in (False, True):
            for model in ("default", "qemu64", "max", "qemu64,+rdrand"):
                with self.subTest(installed=installed, model=model):
                    plan = {"cpu": model, "boot_installed": installed,
                            "inputs": {"bios": {"path": "/tmp/ovmf.fd"}}}
                    command = RUNNER.qemu_command(Path("/tmp/cpu-selection"), plan, "ahci")
                    if model == "default":
                        self.assertNotIn("-cpu", command)
                    else:
                        self.assertEqual(command[command.index("-cpu") + 1], model)

    def test_virtio_rng_is_present_in_installer_and_installed_boot(self):
        for installed in (False, True):
            plan = {"cpu": "qemu64", "boot_installed": installed, "virtio_rng": True,
                    "inputs": {"bios": {"path": "/tmp/ovmf.fd"}}}
            command = RUNNER.qemu_command(Path("/tmp/rng-selection"), plan, "ahci")
            self.assertIn("rng-builtin,id=rng0", command)
            self.assertIn("virtio-rng-pci,rng=rng0", command)

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="xj380-native-runner-test-")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.case = self.work / "predicates"
        self.case.mkdir()

    def write_serial(self, content):
        (self.case / "serial.log").write_text(content)

    def attempt_ready(self, content):
        self.write_serial(content)
        image = {"width": 1024, "height": 700}
        with mock.patch.object(RUNNER, "wait_for", one_attempt), \
                mock.patch.object(RUNNER.time, "sleep"), \
                mock.patch.object(RUNNER, "screenshot", return_value=image):
            return RUNNER.wait_ready(self.case, 10)

    def test_ready_accepts_zero_and_positive_process_ids(self):
        for native_pid, graphics_pid in ((0, 0), (1, 1), (42, 42), (42, 0), (0, 1)):
            with self.subTest(native_pid=native_pid, graphics_pid=graphics_pid):
                self.assertEqual(self.attempt_ready(ready_log(native_pid, graphics_pid)),
                                 {"width": 1024, "height": 700})

    def test_ready_requires_all_real_bootstrap_markers(self):
        content = ready_log(42, 1)
        for line in content.splitlines(keepends=True):
            with self.subTest(missing=line.strip()):
                with self.assertRaises(Pending):
                    self.attempt_ready(content.replace(line, "", 1))
        for altered in (content.replace("published=1", "published=0"),
                        content.replace("root publication result=0", "root publication result=-5"),
                        content.replace("native user launch result=42", "native user launch result=42oops"),
                        content.replace("graphics: installer launch result=1", "graphics: installer launch result=1oops")):
            with self.subTest(altered=altered):
                with self.assertRaises(Pending):
                    self.attempt_ready(altered)

    def test_negative_process_ids_and_bootstrap_halts_fail_immediately(self):
        for native_pid, graphics_pid in ((-1, 0), (-42, 1), (0, -1), (1, -42)):
            with self.subTest(native_pid=native_pid, graphics_pid=graphics_pid):
                with self.assertRaisesRegex(AssertionError, "guest fault"):
                    self.attempt_ready(ready_log(native_pid, graphics_pid))
        markers = ("installer: root preparation failed=-5; no system-root fallback",
                   "installer: pipe mountpoint failed=-5; no system-root fallback",
                   "installer: socket setup failed=-12; no system-root fallback",
                   "installer: native user launch result=-5", "graphics: installer launch result=-12",
                   "Page fault virtual address (cr2)", "KERNEL PANIC", "Assertion failed",
                   "NATIVE_INSTALLER_WINDOW DONE PASS")
        for marker in markers:
            with self.subTest(marker=marker):
                self.write_serial(ready_log() + marker + "\n")
                with self.assertRaisesRegex(AssertionError, "guest fault"):
                    RUNNER.serial(self.case)

    def attempt_success(self, content, green=12, plan=None):
        self.write_serial(content)
        image = {"success_title_green_pixels": green, "png": "host-controlled-screen.png"}
        with mock.patch.object(RUNNER, "wait_for", one_attempt), \
                mock.patch.object(RUNNER, "screenshot", return_value=image) as capture:
            result = RUNNER.wait_success(self.case, plan or {"records": 97, "package_data_bytes": 20392459}, 10)
        return result, capture.call_count

    def test_success_requires_both_durable_phase_and_real_ui_heading(self):
        for phase in (None, 0, 11, 13):
            content = "" if phase is None else f"FACTORY: phase={phase} records=97 data=20392459\n"
            with self.subTest(phase=phase):
                with mock.patch.object(RUNNER, "screenshot", return_value={"png": "progress.png",
                                       "progress_bar_pixels": 100, "success_title_green_pixels": 0}) as capture:
                    self.write_serial(content)
                    with mock.patch.object(RUNNER, "wait_for", one_attempt):
                        with self.assertRaises(Pending):
                            RUNNER.wait_success(self.case, {"records": 97, "package_data_bytes": 20392459}, 10)
                    self.assertEqual(capture.call_count, 0 if phase is None else 1)
        durable = "FACTORY: phase=12 records=97 data=20392459 raw-read=1 raw-written=2\n"
        for green in (0, 1, 11):
            with self.subTest(green=green):
                with self.assertRaises(Pending):
                    self.attempt_success(durable, green)
                self.assertFalse((self.case / "success-screen.json").exists())
        result, captures = self.attempt_success(durable, 12)
        self.assertEqual(captures, 1)
        self.assertTrue(result["real_gui_native_query_success"])
        self.assertTrue(result["factory_activation_durable"])
        self.assertEqual((result["records"], result["package_data_bytes"]), (97, 20392459))
        self.assertEqual(json.loads((self.case / "success-screen.json").read_text()), result)

    def test_success_rejects_incomplete_package_counts_and_bootstrap_failure(self):
        for records, data in ((96, 20392459), (97, 20392458), (0, 0)):
            with self.subTest(records=records, data=data):
                with self.assertRaises(AssertionError):
                    self.attempt_success(f"FACTORY: phase=12 records={records} data={data}\n", 999)
        with self.assertRaisesRegex(AssertionError, "guest fault"):
            self.attempt_success("FACTORY: phase=12 records=97 data=20392459\nno system-root fallback\n", 999)

    def test_native_error_heading_preserves_evidence_and_fails_without_waiting_for_success(self):
        self.write_serial("FACTORY: phase=8 records=97 data=20392459\n")
        image = {"png": "native-error.png", "failure_title_red_pixels": 100,
                 "success_title_green_pixels": 0, "progress_bar_pixels": 0}
        with mock.patch.object(RUNNER, "wait_for", one_attempt), \
                mock.patch.object(RUNNER, "screenshot", return_value=image):
            with self.assertRaisesRegex(AssertionError, "native installer reported an error"):
                RUNNER.wait_success(self.case, {"records": 97, "package_data_bytes": 20392459}, 10)
        self.assertEqual(json.loads((self.case / "failure-screen.json").read_text()), image)
        self.assertFalse((self.case / "success-screen.json").exists())
        self.assertFalse((self.case / "success-screen.json").exists())

    def test_shutdown_needs_guest_event_zero_exit_and_unchanged_source(self):
        valid = {"returncode": 0, "guest_shutdown": [{"event": "SHUTDOWN", "data": {
                 "guest": True, "reason": "guest-shutdown"}}], "forced_stop": False,
                 "failure": None, "source_iso_unchanged": True}
        for changes in ({"returncode": 1}, {"guest_shutdown": []}, {"forced_stop": True},
                        {"failure": "transport failure"}, {"source_iso_unchanged": False}):
            with self.subTest(changes=changes):
                RUNNER.save(self.case / "vm-result.json", {**valid, **changes})
                with self.assertRaises(AssertionError):
                    RUNNER.wait_shutdown(self.case, 1)
        RUNNER.save(self.case / "vm-result.json", valid)
        self.assertEqual(RUNNER.wait_shutdown(self.case, 1), valid)

    @contextlib.contextmanager
    def protocol_fake(self, name):
        work = self.work / name
        work.mkdir()
        case = work / "ahci"
        case.mkdir()
        fake = work / "fake_qmp.py"
        fake.write_text(FAKE_QMP)
        (case / "source.iso").write_bytes(b"host fixture, not an ISO or guest")
        RUNNER.save(work / "manifest.json", [])
        RUNNER.save(work / "plan.json", {"version": 1, "work": str(work), "inputs": {},
                    "runner_sha256": RUNNER.sha(RUNNER_PATH), "manifest_sha256": RUNNER.sha(work / "manifest.json"),
                    "cases": [{"bus": "ahci", "source_iso": str(case / "source.iso"),
                               "source_iso_sha256": RUNNER.sha(case / "source.iso")}]})
        with (work / "supervisor-host.log").open("w") as output:
            process = subprocess.Popen([sys.executable, str(Path(__file__)), "--host-supervisor", str(work), str(fake)],
                                       stdin=subprocess.DEVNULL, stdout=output, stderr=output)
        try:
            deadline = time.monotonic() + 10
            while not (case / "control-ready.json").exists():
                self.assertIsNone(process.poll(), (work / "supervisor-host.log").read_text())
                self.assertLess(time.monotonic(), deadline, "Python QMP fake did not negotiate")
                time.sleep(0.02)
            yield case, process
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)

    def test_stdio_mailbox_correlates_twenty_callers_and_preserves_large_reply(self):
        with self.protocol_fake("transport") as (case, process):
            with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
                results = list(pool.map(lambda value: RUNNER.monitor(case, f"echo {value}"), range(20)))
            self.assertEqual(results, [f'echo {value} response\n"quoted"' for value in range(20)])
            self.assertEqual(RUNNER.monitor(case, "large-reply"), "x" * 131072)
            with self.assertRaisesRegex(AssertionError, "controlled error"):
                RUNNER.monitor(case, "error")
            image = RUNNER.screenshot(case, "host-fake")
            self.assertEqual(image["success_title_green_pixels"], 22)
            self.assertEqual((image["width"], image["height"]), (1024, 700))
            self.assertTrue(Path(image["png"]).read_bytes().startswith(b"\x89PNG\r\n\x1a\n"))
            self.assertEqual(RUNNER.monitor(case, "guest-shutdown"), "")
            self.assertEqual(process.wait(timeout=10), 0)
            result = RUNNER.wait_shutdown(case, 1)
            self.assertIsNone(result["failure"])
            requests = list((case / "mailbox/sent").glob("*.json"))
            responses = list((case / "mailbox/responses").glob("*.json"))
            self.assertEqual(len(requests), 24)
            self.assertEqual({path.name for path in requests}, {path.name for path in responses})
            for response in responses:
                self.assertEqual(json.loads(response.read_text())["id"], response.stem)
            self.assertFalse(list(case.glob("*.sock")))
            command = json.loads((case / "qemu-command.json").read_text())
            self.assertEqual(command[:2], [sys.executable, "-u"])

    def test_stdio_early_exit_and_host_stop_cannot_pass_shutdown(self):
        with self.protocol_fake("early-exit") as (case, process):
            with self.assertRaises(AssertionError):
                RUNNER.monitor(case, "crash")
            self.assertEqual(process.wait(timeout=10), 0)
            result = json.loads((case / "vm-result.json").read_text())
            self.assertEqual(result["returncode"], 7)
            self.assertFalse(result["guest_shutdown"])
            with self.assertRaises(AssertionError):
                RUNNER.wait_shutdown(case, 1)
        with self.protocol_fake("host-stop") as (case, process):
            RUNNER.save(case / "stop-requested.json", {"failure_cleanup": True})
            RUNNER.monitor(case, "quit")
            self.assertEqual(process.wait(timeout=10), 0)
            result = json.loads((case / "vm-result.json").read_text())
            self.assertTrue(result["forced_stop"])
            self.assertFalse(result["guest_shutdown"])
            with self.assertRaises(AssertionError):
                RUNNER.wait_shutdown(case, 1)


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "--host-supervisor":
        host_supervisor(Path(sys.argv[2]), Path(sys.argv[3]))
    else:
        unittest.main()
