# SPDX-License-Identifier: Apache-2.0
"""Exercise the public provider's real base, full and installer staging paths."""
import importlib.util
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
PROVIDER = ROOT / "OpenXJ380"
spec = importlib.util.spec_from_file_location("provider_staging", PROVIDER / "tools/ninja_build.py")
build = importlib.util.module_from_spec(spec)
spec.loader.exec_module(build)


class ProviderStagingTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="xj380-provider-staging-")
        self.addCleanup(self.temporary.cleanup)
        self.work = Path(self.temporary.name)
        self.guide = (PROVIDER / "docs/CONFIG.md").read_bytes()

    def assert_config_guide(self, root):
        self.assertTrue((root / "config").is_dir())
        self.assertFalse((root / "config").is_symlink())
        self.assertFalse((root / "config/README.md").is_symlink())
        self.assertEqual((root / "config/README.md").read_bytes(), self.guide)
        self.assertFalse((root / "EFI/XJ380/root.bin").exists())

    def copy_artifact(self, source, target):
        source, target = Path(source), Path(target)
        if source.is_relative_to(PROVIDER / "out"):
            # Binary artifacts and their generated notices are not needed to
            # test the real staging rules. All source-resource copies stay real.
            if source == PROVIDER / "out/compliance/third-party":
                destination = target / source.name if target.is_dir() else target
                destination.mkdir(parents=True, exist_ok=True)
                (destination / "fixture.txt").write_text("generated third-party notices fixture\n")
            else:
                destination = target / source.name if target.is_dir() else target
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_bytes(b"first-party binary fixture: " + source.name.encode())
            return
        build.run(["cp", "-a", str(source), str(target)])

    def test_base_creates_native_config_without_aliasing_compatibility_directories(self):
        root = self.work / "base"
        with mock.patch.dict(os.environ, {"BF_DIR": str(self.work / "empty-bf")}):
            build.stage_base(root)
        self.assert_config_guide(root)
        for name in ("config", "etc", "system/config"):
            self.assertTrue((root / name).is_dir())
            self.assertFalse((root / name).is_symlink())
        self.assertFalse((root / "system/activept.cfk").exists())

    def test_full_root_contains_provider_guide_marker_notices_and_format_appropriate_links(self):
        for filesystem in (None, "fat32", "ext4"):
            with self.subTest(filesystem=filesystem):
                root = self.work / (filesystem or "default")
                (root / "bin").mkdir(parents=True)
                link = root / "bin/shell-link"
                link.symlink_to("../apps/system/shell/shell.elf")
                dangling = root / "bin/missing-link"
                dangling.symlink_to("does-not-exist")
                with mock.patch.object(build, "cp", side_effect=self.copy_artifact), \
                     mock.patch.dict(os.environ, {"BF_DIR": str(self.work / "empty-bf")}):
                    options = {} if filesystem is None else {"filesystem": filesystem}
                    build.stage_full_system(root, include_linux_compat=False, **options)
                self.assert_config_guide(root)
                self.assertEqual((root / "system/activept.cfk").read_bytes(), b"OpenXJ380 system root\n")
                self.assertEqual((root / "system/licenses/native-ext4/LICENSE").read_bytes(),
                                 (PROVIDER / "LICENSE").read_bytes())
                self.assertEqual((root / "system/licenses/native-ide/LICENSE").read_bytes(),
                                 (PROVIDER / "LICENSE").read_bytes())
                for name in ("PROVENANCE.md", "SOURCE.json"):
                    self.assertEqual((root / "system/licenses/native-ide" / name).read_bytes(),
                                     (PROVIDER / "driver/ide" / name).read_bytes())
                for name in ("IDE.md", "IDE_LICENSE_AUDIT.md"):
                    self.assertEqual((root / "system/docs" / name).read_bytes(),
                                     (PROVIDER / "docs" / name).read_bytes())
                for name in ("REFERENCES.json", "LWEXT4_BSD_NOTICE.txt"):
                    self.assertEqual((root / "system/licenses/native-ext4" / name).read_bytes(),
                                     (PROVIDER / "driver/fs/ext4" / name).read_bytes())
                for name in ("PROVENANCE.md", "SOURCE.json", "REFERENCES.json", "UINXED_LICENSE.txt", "UINXED_NOTICE.txt",
                 "DISCUTILS_LICENSE.txt", "DISCUTILS_NOTICE.txt"):
                    self.assertEqual((root / "system/licenses/native-ntfs" / name).read_bytes(),
                                     (PROVIDER / "driver/fs/ntfs" / name).read_bytes())
                self.assertEqual((root / "system/docs/NTFS.md").read_bytes(),
                                 (PROVIDER / "docs/NTFS.md").read_bytes())
                for name in ("PROVENANCE.md", "SOURCE.json", "REFERENCES.json"):
                    self.assertEqual((root / "system/licenses/native-iso9660" / name).read_bytes(),
                                     (PROVIDER / "driver/fs/iso9660" / name).read_bytes())
                self.assertEqual((root / "system/licenses/native-iso9660/LICENSE").read_bytes(),
                                 (PROVIDER / "LICENSE").read_bytes())
                self.assertEqual((root / "system/docs/ISO9660.md").read_bytes(),
                                 (PROVIDER / "docs/ISO9660.md").read_bytes())
                self.assertEqual((root / "system/docs/NTFS_WRITE_DESIGN.md").read_bytes(),
                                 (PROVIDER / "docs/NTFS_WRITE_DESIGN.md").read_bytes())
                self.assertTrue((root / "system/licenses/third-party/fixture.txt").is_file())
                if filesystem != "fat32":
                    self.assertTrue(link.is_symlink())
                    self.assertEqual(os.readlink(link), "../apps/system/shell/shell.elf")
                    self.assertTrue(dangling.is_symlink())
                else:
                    self.assertFalse(link.is_symlink())
                    self.assertEqual(link.read_bytes(), (root / "apps/system/shell/shell.elf").read_bytes())
                    self.assertFalse(dangling.exists() or dangling.is_symlink())

    def test_installer_temporary_root_only_adds_guide_without_ext4_packaging(self):
        root = self.work / "installer-root"
        output = self.work / "installer-root.pak"
        execute = build.run
        packing = []

        def stage_or_record(arguments, **kwargs):
            if arguments[:2] == ["python3", "tools/make_pak.py"]:
                # The existing payload packer is outside this directory-guide
                # regression; record its unchanged invocation without producing
                # installer artifacts or requiring a build.
                packing.append(arguments)
                return
            execute(arguments, **kwargs)

        with mock.patch.dict(os.environ, {"INSTALLER_ROOT": str(root), "INSTALLER_ROOT_PAK": str(output),
                                          "VDISK_FS": "ext4", "MAKE_PAK": "tools/make_pak.py"}), \
             mock.patch.object(build, "cp", side_effect=self.copy_artifact), \
             mock.patch.object(build, "run", side_effect=stage_or_record), \
             mock.patch.object(build, "stage_full_system") as full, \
             mock.patch.object(build, "vdisk") as disk:
            build.installer_root_stage()
        self.assert_config_guide(root)
        self.assertTrue((root / "apps/system/shell/shell.elf").is_file())
        self.assertEqual(packing, [["python3", "tools/make_pak.py", str(root), str(output)]])
        full.assert_not_called()
        disk.assert_not_called()
        self.assertFalse((root / "EFI").exists())
        self.assertFalse((root / "system/activept.cfk").exists())
        self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
