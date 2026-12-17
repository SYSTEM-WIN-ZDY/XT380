# SPDX-License-Identifier: Apache-2.0
"""Ensure newly linked NTFS inputs cannot silently escape the reviewed scope."""
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1] / "OpenXJ380"
spec = importlib.util.spec_from_file_location("ntfs_policy", ROOT / "tools/check_ntfs_sources.py")
policy = importlib.util.module_from_spec(spec)
spec.loader.exec_module(policy)


class NtfsSourcePolicyTests(unittest.TestCase):
    def test_current_inventory_matches(self):
        policy.check(ROOT)

    def test_manifest_cannot_drop_required_notices(self):
        with tempfile.TemporaryDirectory(prefix="ntfs-policy-") as temporary:
            root = Path(temporary)
            directory = root / "driver/fs/ntfs"
            shutil.copytree(ROOT / "driver/fs/ntfs", directory)
            manifest = json.loads((directory / "SOURCE.json").read_text())
            manifest["notices"] = {}
            (directory / "SOURCE.json").write_text(json.dumps(manifest))
            with self.assertRaisesRegex(ValueError, "upstream notice"):
                policy.check(root)

    def test_host_diagnostic_artifacts_cannot_enter_driver_inputs(self):
        for extension in (".pdb", ".exe", ".sys", ".etl", ".iso", ".wim", ".img", ".vmdk"):
            with self.subTest(extension=extension), tempfile.TemporaryDirectory(prefix="ntfs-policy-") as temporary:
                root = Path(temporary)
                directory = root / "driver/fs/ntfs"
                shutil.copytree(ROOT / "driver/fs/ntfs", directory)
                (directory / ("diagnostic" + extension)).write_bytes(b"original test sentinel")
                with self.assertRaisesRegex(ValueError, "unreviewed linked/source input"):
                    policy.check(root)

    def test_changed_source_extra_implementation_and_missing_license_fail(self):
        for mutation in ("source", "extra", "license", "mit_license", "references", "write_scope", "control_scope",
                         "include", "copyleft"):
            with self.subTest(mutation=mutation), tempfile.TemporaryDirectory(prefix="ntfs-policy-") as temporary:
                root = Path(temporary)
                directory = root / "driver/fs/ntfs"
                shutil.copytree(ROOT / "driver/fs/ntfs", directory)
                header = root / "include/fs/ntfs/ntfs.h"
                header.parent.mkdir(parents=True)
                shutil.copyfile(ROOT / "include/fs/ntfs/ntfs.h", header)
                if mutation == "source":
                    with (directory / "native.cpp").open("a") as stream:
                        stream.write("\n// unreviewed change\n")
                elif mutation == "extra":
                    (directory / "unreviewed.c").write_text("// new implementation\n")
                elif mutation == "license":
                    (directory / "UINXED_LICENSE.txt").unlink()
                elif mutation == "mit_license":
                    (directory / "DISCUTILS_NOTICE.txt").unlink()
                elif mutation == "references":
                    (directory / "REFERENCES.json").write_text('{}\n')
                elif mutation == "write_scope":
                    manifest = json.loads((directory / "SOURCE.json").read_text())
                    manifest["experimental_write_profile"]["profile_id"] = "unreviewed-foreign-recovery"
                    (directory / "SOURCE.json").write_text(json.dumps(manifest))
                elif mutation == "control_scope":
                    manifest = json.loads((directory / "SOURCE.json").read_text())
                    manifest["experimental_write_profile"]["windows_control_records"]["minimum_client_header"] = 32
                    (directory / "SOURCE.json").write_text(json.dumps(manifest))
                else:
                    source = directory / "native.cpp"
                    prefix = '#include <unreviewed_ntfs_library.h>\n' if mutation == "include" else \
                             '// GNU General Public License\n'
                    source.write_text(prefix + source.read_text())
                    manifest = json.loads((directory / "SOURCE.json").read_text())
                    manifest["sources"]["native.cpp"] = hashlib.sha256(source.read_bytes()).hexdigest()
                    (directory / "SOURCE.json").write_text(json.dumps(manifest))
                with self.assertRaises(ValueError):
                    policy.check(root)


if __name__ == "__main__":
    unittest.main()
