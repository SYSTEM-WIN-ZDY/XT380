"""Exercise final image identity after importing a package distribution root."""

import importlib.util
import os
import subprocess
import tempfile
import unittest
from contextlib import ExitStack
from pathlib import Path
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("ninja_build", ROOT / "tools/ninja_build.py")
build = importlib.util.module_from_spec(spec)
spec.loader.exec_module(build)


class ImageIdentityTests(unittest.TestCase):
    def assert_identity(self, root):
        expected = (ROOT / "resources/etc/os-release").read_bytes()
        self.assertIn(b'ID=xj380\n', expected)
        self.assertIn(b'PRETTY_NAME="XJ380 Singularity 1.0.0"\n', expected)
        for rel in ("etc/os-release", "usr/lib/os-release"):
            path = root / rel
            self.assertFalse(path.is_symlink())
            self.assertEqual(path.read_bytes(), expected)

    def test_minimal_and_complete_images_keep_product_identity(self):
        for complete in (False, True):
            with self.subTest(complete=complete), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp) / "image"
                prepared = Path(tmp) / "prepared"
                (prepared / "usr/lib").mkdir(parents=True)
                (prepared / "etc").mkdir()
                void_release = prepared / "usr/lib/os-release"
                void_release.write_text('NAME="Void"\nID=void\nPRETTY_NAME="Void Linux"\n')
                (prepared / "etc/os-release").symlink_to("../usr/lib/os-release")
                (prepared / "usr/lib/example.so").write_bytes(b"package payload")

                def import_packages(image_root):
                    build.run(["sh", "tools/stage_prepared_root.sh", str(prepared), str(image_root)])
                    self.assertIn("Void Linux", (image_root / "etc/os-release").read_text())

                with ExitStack() as stack:
                    stack.enter_context(patch.dict(os.environ, {"BF_DIR": str(Path(tmp) / "empty-bf")}))
                    # Keep the real base staging, package overlay and link conversion;
                    # unrelated apps, fonts and modules are not needed for this regression.
                    for name in ("cp", "cp_glob", "copy_system_apps", "copy_common_assets",
                                 "copy_modules", "copy_stardust_examples"):
                        stack.enter_context(patch.object(build, name))
                    overlay = stack.enter_context(patch.object(build, "stage_linux_compat", side_effect=import_packages))
                    build.stage_full_system(root, include_linux_compat=complete)
                    self.assertEqual(overlay.call_count, int(complete))

                self.assert_identity(root)
                self.assertIn("Void Linux", void_release.read_text())
                if complete:
                    self.assertEqual((root / "usr/lib/example.so").read_bytes(), b"package payload")

    def test_replaces_inherited_links_without_writing_their_targets(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "image"
            outside = Path(tmp) / "external-release"
            outside.write_text("external file must remain unchanged\n")
            for rel in ("etc/os-release", "usr/lib/os-release"):
                path = root / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.symlink_to(outside)
            subprocess.run(["sh", "tools/stage_os_release.sh", str(root)], cwd=ROOT, check=True)
            self.assert_identity(root)
            self.assertEqual(outside.read_text(), "external file must remain unchanged\n")


if __name__ == "__main__":
    unittest.main()
