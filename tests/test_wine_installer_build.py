# SPDX-License-Identifier: Apache-2.0
"""Check the Wine installer entry points without invoking Ninja, packagers or QEMU."""
from contextlib import ExitStack
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from tools import build_guard, ninja_build as build, wine_runtime


class WineInstallerBuildTests(unittest.TestCase):
    def test_combined_goals_only_and_pause_before_exec(self):
        for args, expected in (
            (["installed.iso", "wine"], ["wine-installer-iso"]),
            (["-j", "8", "installer.iso", "wine", "-n"], ["-j", "8", "wine-installer-iso", "-n"]),
            (["wine", "-fbuild.ninja", "installed.iso", "size"], ["wine-installer-iso", "-fbuild.ninja", "size"]),
            (["--", "installer.iso", "wine"], ["--", "wine-installer-iso"]),
        ):
            with self.subTest(args=args), patch.object(sys, "argv", ["ninja", *args]), \
                 patch.object(build_guard, "find_ninja", return_value="system-ninja"), \
                 patch.object(os, "execv") as execute:
                build_guard.main()
                execute.assert_called_once_with("system-ninja", ["system-ninja", *expected])
        for args in (["wine"], ["installer.iso"], ["wine-image", "installer.iso"],
                     ["-t", "clean", "installer.iso", "wine"], ["-ntcommands", "installed.iso", "wine"],
                     ["-f", "wine", "installer.iso"], ["-C", "installer.iso", "wine"]):
            self.assertEqual(build_guard.ninja_arguments(args), args)
        with tempfile.TemporaryDirectory() as directory, patch.object(build_guard, "ROOT", Path(directory)), \
             patch.object(sys, "argv", ["ninja", "installed.iso", "wine"]), \
             patch.object(build_guard, "find_ninja") as lookup, patch.object(os, "execv") as execute:
            (Path(directory) / ".dontclean").touch()
            with self.assertRaises(SystemExit):
                build_guard.main()
            lookup.assert_not_called()
            execute.assert_not_called()

    def test_isolated_target_has_no_vm_or_probe_dependencies(self):
        with tempfile.TemporaryDirectory() as directory:
            graph = Path(directory) / "build.ninja"
            subprocess.run([sys.executable, "-B", "tools/gen_ninja.py", "--out", str(graph)],
                           cwd=build.ROOT, check=True)
            text = graph.read_text()
        edge = text.split("build wine-installer-iso XJ380-installer-wine.iso: python_cmd ", 1)[1].split("\n\n", 1)[0]
        for dependency in ("out/kernel.krl", "out/installer.elf", "out/x11.elf", "tools/wine_installer.py",
                           "tools/wine_runtime.lock.json", "tools/wine_gui.sh", "tools/wine_console.sh",
                           "tools/make_installer_iso.sh", "tools/check_installer_payloads.py", "out/.ninja-preflight"):
            self.assertIn(dependency, edge.split())
        self.assertIn("\n  cmd = wine-installer-iso\n", edge)
        for target in ("wine", "wine-fetch", "wine-image", "installer.system.stage", "installer.root.stage",
                       "tests/wine_hello.c", "tests/test_wine_abi.py"):
            self.assertNotIn(target, edge.split())
        normal = text.split("build installer.iso XJ380-installer.iso:", 1)[1].split("\n\n", 1)[0]
        self.assertIn("installer.system.stage installer.root.stage", normal)
        self.assertIn("tools/wine_installer.py", normal.split())
        self.assertNotIn("wine-installer-iso", normal.split())

    def test_missing_wine_dependencies_stop_complete_packaging(self):
        with patch.object(wine_runtime, "fetch", side_effect=OSError("missing archive")), \
                patch.object(build, "stage_full_system") as stage, patch.object(build, "run") as run, \
                patch.object(build, "reset_dir"), patch.object(build, "installer_prepare"):
            with self.assertRaisesRegex(SystemExit, "Wine dependencies: missing archive"):
                build.vdisk(complete=True, filesystem="ext4")
            with self.assertRaisesRegex(SystemExit, "Wine dependencies: missing archive"):
                build.installer_system_stage(filesystem="ext4")
            stage.assert_not_called()
            run.assert_not_called()

    def test_private_stages_and_iso_script_only(self):
        with ExitStack() as stack:
            work = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            staging = stack.enter_context(patch.object(build.tempfile, "TemporaryDirectory"))
            staging.return_value.__enter__.return_value = str(work)
            stack.enter_context(patch.dict(os.environ, {"INSTALLER_SYSTEM_PAK": "regular-system.pak",
                                                       "INSTALLER_ROOT_PAK": "regular-root.pak",
                                                       "INSTALLER_BOOT_ROOT": "regular-boot",
                                                       "INSTALLER_ISO_ROOT": "regular-iso"}, clear=True))
            stack.enter_context(patch.object(sys, "argv", ["ninja_build.py", "wine-installer-iso"]))
            for method in ("reset_dir", "cp", "copy_app", "copy_native_rtld", "copy_epf_rtld", "copy_common_assets"):
                stack.enter_context(patch.object(build, method))
            prepare = stack.enter_context(patch.object(build, "installer_prepare"))
            base = stack.enter_context(patch.object(build, "stage_full_system"))
            fetch = stack.enter_context(patch.object(wine_runtime, "fetch"))
            overlay = stack.enter_context(patch.object(wine_runtime, "stage_desktop"))
            disk = stack.enter_context(patch.object(wine_runtime, "ensure_image"))
            run = stack.enter_context(patch.object(build, "run"))
            build.main()
            staging.assert_called_once_with(prefix="xj380-installer-wine-", dir="/var/tmp")
            prepare.assert_called_once_with()
            fetch.assert_called_once_with()
            base.assert_called_once_with(work / "system-root", include_linux_compat=True, filesystem="ext4")
            overlay.assert_called_once_with(work / "system-root")
            disk.assert_not_called()
            system, installer, iso = run.call_args_list
            self.assertEqual(system.args[0], ["python3", "tools/make_pak.py", str(work / "system-root"),
                                              str(work / "system-payload.pak"), "--format", "pak2"])
            self.assertEqual(installer.args[0], ["python3", "tools/make_pak.py", str(work / "installer-root"),
                                                 str(work / "installer-root.pak")])
            self.assertEqual(iso.args[0], ["sh", "tools/make_installer_iso.sh", str(work / "iso-root"),
                                           "out/BOOTX64.efi", "out/kernel.krl", str(work / "installer-root.pak"),
                                           str(work / "system-payload.pak"), str(work / "installer-boot")])
            self.assertEqual(iso.kwargs["env_extra"], {"WINE_INSTALLER": "1"})
            run.reset_mock()
            build.installer_iso()
            run.assert_called_once_with(["sh", "tools/make_installer_iso.sh", "regular-iso", "out/BOOTX64.efi",
                                         "out/kernel.krl", "regular-root.pak", "regular-system.pak", "regular-boot"],
                                        env_extra={"WINE_INSTALLER": "complete"})


if __name__ == "__main__":
    unittest.main()
