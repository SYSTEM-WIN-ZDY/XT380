# SPDX-License-Identifier: Apache-2.0
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1] / "OpenXJ380"
_spec = importlib.util.spec_from_file_location("iso9660_policy", ROOT / "tools/check_iso9660_sources.py")
policy = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(policy)


class Iso9660SourcePolicyTests(unittest.TestCase):
    def test_current_reviewed_inputs(self):
        policy.check(ROOT)

    def test_unreviewed_source_dependency_and_license_are_rejected(self):
        for change in ("source", "include", "license", "provenance", "extra"):
            with self.subTest(change=change), tempfile.TemporaryDirectory(prefix="xj380-iso-policy-") as temporary:
                root = Path(temporary)
                shutil.copytree(ROOT / policy.DIRECTORY, root / policy.DIRECTORY)
                header = root / policy.PUBLIC_HEADER
                header.parent.mkdir(parents=True)
                header.write_bytes((ROOT / policy.PUBLIC_HEADER).read_bytes())
                directory = root / policy.DIRECTORY
                path = directory / "native.h"
                if change == "extra":
                    (directory / "unreviewed.cpp").write_text("// SPDX-License-Identifier: Apache-2.0\n")
                elif change == "provenance":
                    with (directory / "PROVENANCE.md").open("a") as stream:
                        stream.write("\nunreviewed provenance change\n")
                else:
                    with path.open("a") as stream:
                        stream.write({"source": "\n// unreviewed source edit\n", "include": "\n#include <new_library.h>\n",
                                      "license": "\n// SPDX-License-Identifier: GPL-3.0-only\n"}[change])
                    if change != "source":
                        manifest = json.loads((directory / "SOURCE.json").read_text())
                        manifest["files"][str(policy.DIRECTORY / "native.h")] = hashlib.sha256(path.read_bytes()).hexdigest()
                        (directory / "SOURCE.json").write_text(json.dumps(manifest))
                with self.assertRaises(ValueError):
                    policy.check(root)
