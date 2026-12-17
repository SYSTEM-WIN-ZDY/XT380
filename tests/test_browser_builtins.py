# SPDX-License-Identifier: Apache-2.0
"""Resolve the existing compiler-rt dependency across compiler/package layouts."""
from contextlib import ExitStack
from glob import glob
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

from tools import ninja_build as build


FILENAME = "libclang_rt.builtins-x86_64.a"


class BrowserBuiltinsTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="xj380-builtins-")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.stack = ExitStack()
        self.addCleanup(self.stack.close)
        self.stack.enter_context(mock.patch.dict(os.environ, {"BROWSER_BUILTINS": ""}))
        self.stack.enter_context(mock.patch.object(build, "find_tool", return_value="fixture-clang"))
        self.capture = self.stack.enter_context(mock.patch.object(build, "capture", return_value=""))
        # Exercise real glob traversal, including symlinks, without host libraries
        # accidentally satisfying a simulated missing-runtime installation.
        self.stack.enter_context(
            mock.patch.object(build.glob, "glob",
                              side_effect=lambda pattern: glob(str(self.work / pattern.lstrip("/"))))
        )

    def archive(self, relative):
        path = self.work / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"compiler runtime fixture")
        return path

    def queries(self, answers):
        self.capture.side_effect = lambda command: answers.get(tuple(command[1:]), "")

    def test_explicit_override_has_priority(self):
        archive = self.archive("explicit runtime/override.a")
        with mock.patch.dict(os.environ, {"BROWSER_BUILTINS": str(archive)}):
            self.assertEqual(build.find_browser_builtins(), (str(archive), "BROWSER_BUILTINS"))
        self.capture.assert_not_called()

    def test_invalid_override_is_reported_without_silent_fallback(self):
        self.archive("usr/lib/clang/18/lib/linux/" + FILENAME)
        with mock.patch.dict(os.environ, {"BROWSER_BUILTINS": str(self.work / "missing.a")}):
            path, reason = build.find_browser_builtins()
        self.assertIsNone(path)
        self.assertIn("BROWSER_BUILTINS points to a missing file", reason)
        self.capture.assert_not_called()

    def test_selected_compiler_runtime_takes_priority_over_other_installed_versions(self):
        archive = self.archive("selected clang/runtime/" + FILENAME)
        self.archive("usr/lib/clang/18/lib/linux/" + FILENAME)
        self.queries({("--rtlib=compiler-rt", "--print-libgcc-file-name"): str(archive)})
        self.assertEqual(build.find_browser_builtins()[0], str(archive))

    def test_wrong_runtime_or_architecture_does_not_replace_x86_64_builtins(self):
        archive = self.archive("selected/runtime/" + FILENAME)
        for wrong_name in ("libgcc.a", "libclang_rt.builtins-aarch64.a"):
            with self.subTest(wrong_name=wrong_name):
                wrong = self.archive("wrong/" + wrong_name)
                self.queries({("--rtlib=compiler-rt", "--print-libgcc-file-name"): str(wrong),
                              ("--print-runtime-dir",): str(archive.parent)})
                self.assertEqual(build.find_browser_builtins()[0], str(archive))

    def test_resource_directory_supports_older_driver_queries(self):
        archive = self.archive("selected/resource/lib/linux/" + FILENAME)
        self.queries({("--print-resource-dir",): str(self.work / "selected/resource")})
        self.assertEqual(build.find_browser_builtins()[0], str(archive))

    def test_versioned_ubuntu_llvm_package_directory(self):
        archive = self.archive("usr/lib/llvm-18/lib/clang/18/lib/linux/" + FILENAME)
        self.assertEqual(build.find_browser_builtins()[0], str(archive))

    def test_legacy_version_directory_symlink(self):
        resource = self.work / "compiler/resource"
        self.archive("compiler/resource/lib/linux/" + FILENAME)
        link = self.work / "usr/lib/clang/18"
        link.parent.mkdir(parents=True)
        link.symlink_to(resource, target_is_directory=True)
        self.assertEqual(build.find_browser_builtins()[0], str(link / "lib/linux" / FILENAME))

    def test_missing_runtime_explains_required_package(self):
        path, reason = build.find_browser_builtins()
        self.assertIsNone(path)
        self.assertIn("libclang-rt-dev", reason)


if __name__ == "__main__":
    unittest.main()
