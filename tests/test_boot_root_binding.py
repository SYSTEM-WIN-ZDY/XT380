# SPDX-License-Identifier: Apache-2.0
"""Production EFI binding parsing/selection and old BOOT_CONFIG boundary checks."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class BootRootBindingTests(unittest.TestCase):
    def test_binding_selection_and_legacy_object_bounds(self):
        boot = (ROOT / "boot/bootx64.c").read_text()
        provider_boot = (ROOT / "OpenXJ380/boot/bootx64.c").read_text()
        self.assertNotIn("open_system_volume", boot)

        def function(marker):
            start = boot.index(marker)
            opening = boot.index("{", start)
            depth, end = 1, opening + 1
            while depth:
                depth += (boot[end] == "{") - (boot[end] == "}")
                end += 1
            return boot[start:end]

        markers = ["static int boot_volume_has_system_markers(", "static EFI_STATUS read_boot_root_binding(",
                   "static int boot_device_path_matches_root_binding(",
                   "static int boot_loaded_esp_matches_root_binding("]
        for marker in markers:
            self.assertIn(function(marker), provider_boot)
        selection_start = boot.index("    status = read_boot_root_binding(root, &root_binding, &bound_root_mode);")
        selection_end = boot.index('    boot_status("Mapping kernel image");', selection_start)
        selection = boot[selection_start:selection_end].replace("puts(", "boot_puts(")
        self.assertIn(boot[selection_start:selection_end], provider_boot)
        header = (ROOT / "boot/include/boot.h").read_text()
        declaration = header[header.index("typedef struct"):header.index("#endif")]
        flags = "\n".join(line for line in header.splitlines() if line.startswith("#define BOOT_FLAG_"))
        main = (ROOT / "OpenXJ380/kernel/main.cpp").read_text()
        start = main.index("    // Old bootloaders provide only the legacy prefix")
        end = main.index("    BOOT_CONFIG &BootConfig =", start)
        copy = main[start:end]
        product = (ROOT / "special/main.cpp").read_text()
        self.assertIn(copy, product)
        shared = (ROOT / "OpenXJ380/include/efi/root_binding.h").read_bytes()
        self.assertEqual(shared, (ROOT / "include/efi/root_binding.h").read_bytes())
        for filename in ["boot/include/boot.h", "OpenXJ380/boot/include/boot.h",
                         "include/efi/boot.h", "OpenXJ380/include/efi/boot.h"]:
            text = (ROOT / filename).read_text()
            self.assertIn("XJ_ROOT_BINDING root_binding;", text)
            self.assertIn("BOOT_CONFIG_LEGACY_BYTES __builtin_offsetof(BOOT_CONFIG, root_binding)", text)
        with tempfile.TemporaryDirectory(prefix="xj380-boot-root-binding-") as directory:
            work = Path(directory)
            (work / "binding_production.inc").write_text("\n".join(function(marker) for marker in markers))
            (work / "binding_select_production.inc").write_text(selection)
            (work / "binding_package_magic_production.inc").write_text(
                function("static int boot_installer_package_magic("))
            (work / "binding_config_production.inc").write_text(flags + "\n" + declaration)
            (work / "binding_copy_production.inc").write_text(copy)
            binary = work / "boot-binding"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/boot_root_binding_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=20,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
