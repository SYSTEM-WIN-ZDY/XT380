# SPDX-License-Identifier: Apache-2.0
"""Exercise the scoped ext4 source policy with independent disposable trees."""

import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("ext4_source_policy", ROOT / "OpenXJ380/tools/check_ext4_sources.py")
POLICY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(POLICY)
NOTICE = "// SPDX-License-Identifier: Apache-2.0\n"


class Ext4SourcePolicyTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="xj380-ext4-source-policy-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.driver = self.root / "driver/fs/ext4"
        self.driver.mkdir(parents=True)
        (self.driver / "native.h").write_text(NOTICE + "#pragma once\n#include <stdint.h>\n")
        (self.driver / "native.cpp").write_text(NOTICE + '#include "native.h"\n#include <errno.h>\n')
        (self.driver / "ext4.cpp").write_text(NOTICE + '#include "native.h"\n')
        self.manifest = {
            "schema_version": 1,
            "implementation": "first-party-native-ext4",
            "license": "Apache-2.0",
            "new_external_implementations": [],
            "new_link_archives": [],
            "sources": [],
        }
        self.record_sources()

    def record_sources(self):
        self.manifest["sources"] = [
            {"path": path.name, "sha256": hashlib.sha256(path.read_bytes()).hexdigest(), "spdx": "Apache-2.0"}
            for path in sorted(self.driver.glob("*")) if path.suffix in {".c", ".cpp", ".h"}
        ]
        self.write_manifest()

    def write_manifest(self):
        (self.driver / "SOURCE.json").write_text(json.dumps(self.manifest))

    def test_valid_first_party_inventory(self):
        self.assertEqual(POLICY.audit(self.root), ["ext4.cpp", "native.cpp", "native.h"])

    def test_shared_checksum_header_has_the_native_include_boundary(self):
        header = self.driver / "crc32c.h"
        header.write_text(NOTICE + "#pragma once\n#include <stdint.h>\n")
        self.record_sources()
        self.assertIn("crc32c.h", POLICY.audit(self.root))
        with header.open("a") as stream:
            stream.write("#include <stdio.h>\n")
        self.record_sources()
        with self.assertRaisesRegex(POLICY.PolicyError, "unapproved native include"):
            POLICY.audit(self.root)

    def test_missing_manifest_fails_closed(self):
        (self.driver / "SOURCE.json").unlink()
        with self.assertRaisesRegex(POLICY.PolicyError, "cannot read SOURCE.json"):
            POLICY.audit(self.root)

    def test_duplicate_json_policy_field_is_rejected(self):
        encoded = json.dumps(self.manifest)
        encoded = encoded.replace('"license": "Apache-2.0"',
                                  '"license": "GPL-2.0-only", "license": "Apache-2.0"', 1)
        (self.driver / "SOURCE.json").write_text(encoded)
        with self.assertRaisesRegex(POLICY.PolicyError, "duplicate JSON field"):
            POLICY.audit(self.root)

    def test_unlisted_source_and_missing_file_are_rejected(self):
        extra = self.driver / "unreviewed.c"
        extra.write_text(NOTICE + "int extra;\n")
        with self.assertRaisesRegex(POLICY.PolicyError, "unlisted=.*unreviewed.c"):
            POLICY.audit(self.root)
        extra.unlink()
        (self.driver / "ext4.cpp").unlink()
        with self.assertRaisesRegex(POLICY.PolicyError, "missing=.*ext4.cpp"):
            POLICY.audit(self.root)

    def test_content_change_requires_inventory_review(self):
        with (self.driver / "native.cpp").open("a") as stream:
            stream.write("int changed;\n")
        with self.assertRaisesRegex(POLICY.PolicyError, "source hash changed"):
            POLICY.audit(self.root)

    def test_disallowed_source_spdx_is_rejected_even_with_matching_hash(self):
        (self.driver / "native.cpp").write_text("// SPDX-License-Identifier: GPL-2.0-only\nint x;\n")
        self.record_sources()
        with self.assertRaisesRegex(POLICY.PolicyError, "SPDX source notice"):
            POLICY.audit(self.root)

    def test_contradictory_copyleft_header_is_rejected(self):
        (self.driver / "native.cpp").write_text(NOTICE + "// Licensed under the GNU General Public License.\n")
        self.record_sources()
        with self.assertRaisesRegex(POLICY.PolicyError, "copyleft notice"):
            POLICY.audit(self.root)

    def test_manifest_cannot_approve_different_license_or_external_inputs(self):
        for field, value, diagnostic in (
            ("license", "MIT", "manifest license"),
            ("new_external_implementations", ["an-unreviewed-library"], "external implementations"),
            ("new_link_archives", ["somewhere/libbackend.a"], "link archives"),
        ):
            with self.subTest(field=field):
                original = self.manifest[field]
                self.manifest[field] = value
                self.write_manifest()
                with self.assertRaisesRegex(POLICY.PolicyError, diagnostic):
                    POLICY.audit(self.root)
                self.manifest[field] = original
                self.write_manifest()

    def test_native_parser_rejects_external_or_computed_includes(self):
        for directive in ('#include "external.h"', '#include <stdio.h>', '#include HEADER_MACRO',
                          '#include_next <errno.h>', '#import "native.h"',
                          '%:include "external.h"', '#include/**/"external.h"',
                          '#inc\\\nlude "external.h"', '#inc\\ \nlude "external.h"'):
            with self.subTest(directive=directive):
                (self.driver / "native.cpp").write_text(NOTICE + directive + "\n")
                self.record_sources()
                with self.assertRaisesRegex(POLICY.PolicyError, "include/import|include must|unapproved native include"):
                    POLICY.audit(self.root)

    def test_unreviewed_archive_or_alternate_language_input_is_rejected(self):
        for name in ("backend.a", "hidden.o", "extra.rs", "implementation.inc"):
            with self.subTest(name=name):
                path = self.driver / name
                path.write_bytes(b"unreviewed input")
                with self.assertRaisesRegex(POLICY.PolicyError, "unreviewed implementation or binary input"):
                    POLICY.audit(self.root)
                path.unlink()

    def test_symlinked_source_is_rejected(self):
        source = self.driver / "ext4.cpp"
        source.unlink()
        target = self.root / "outside.cpp"
        target.write_text(NOTICE + "int outside;\n")
        try:
            source.symlink_to(target)
        except OSError:
            self.skipTest("host does not permit fixture symlinks")
        self.record_sources()
        with self.assertRaisesRegex(POLICY.PolicyError, "symlinked driver input"):
            POLICY.audit(self.root)

    def test_duplicate_and_escaping_inventory_paths_are_rejected(self):
        self.manifest["sources"].append(dict(self.manifest["sources"][0]))
        self.write_manifest()
        with self.assertRaisesRegex(POLICY.PolicyError, "duplicate source entry"):
            POLICY.audit(self.root)
        self.manifest["sources"].pop()
        self.manifest["sources"][0]["path"] = "../outside.cpp"
        self.write_manifest()
        with self.assertRaisesRegex(POLICY.PolicyError, "unsafe source path"):
            POLICY.audit(self.root)

    def add_reference_record(self):
        upstream = ROOT / "OpenXJ380/driver/fs/ext4"
        for name in ("REFERENCES.json", "LWEXT4_BSD_NOTICE.txt", "io_cache.h"):
            (self.driver / name).write_bytes((upstream / name).read_bytes())
        self.record_sources()

    def test_design_reference_record_preserves_notices_without_approving_imports(self):
        self.add_reference_record()
        POLICY.audit(self.root)
        record_path = self.driver / "REFERENCES.json"
        record = json.loads(record_path.read_text())
        record["copied_or_translated_implementation"] = True
        record_path.write_text(json.dumps(record))
        with self.assertRaisesRegex(POLICY.PolicyError, "reuse requires"):
            POLICY.audit(self.root)

    def test_missing_changed_notice_and_excluded_reference_are_rejected(self):
        self.add_reference_record()
        notice = self.driver / "LWEXT4_BSD_NOTICE.txt"
        original = notice.read_bytes()
        notice.write_bytes(original + b"changed\n")
        with self.assertRaisesRegex(POLICY.PolicyError, "notice hash changed"):
            POLICY.audit(self.root)
        notice.unlink()
        with self.assertRaisesRegex(POLICY.PolicyError, "missing BSD"):
            POLICY.audit(self.root)
        notice.write_bytes(original)
        path = self.driver / "REFERENCES.json"
        record = json.loads(path.read_text())
        record["sources"][0]["path"] = "src/ext4_extent.c"
        path.write_text(json.dumps(record))
        with self.assertRaisesRegex(POLICY.PolicyError, "unreviewed or excluded"):
            POLICY.audit(self.root)
        path.unlink()
        with self.assertRaisesRegex(POLICY.PolicyError, "missing.*REFERENCES"):
            POLICY.audit(self.root)

    def test_excluded_upstream_filenames_cannot_be_relabelled_as_first_party(self):
        for name in ("ext4_extent.c", "ext4_extents.c", "ext4_xattr.c"):
            source = self.driver / name
            source.write_text(NOTICE + "int excluded;\n")
            self.record_sources()
            with self.assertRaisesRegex(POLICY.PolicyError, "excluded upstream implementation"):
                POLICY.audit(self.root)
            source.unlink()


if __name__ == "__main__":
    unittest.main()
