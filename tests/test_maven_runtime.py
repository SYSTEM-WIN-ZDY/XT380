# SPDX-License-Identifier: Apache-2.0
"""Check archive identity, all-or-nothing path validation and retained license files."""
import hashlib
import io
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest import mock

from tools import maven_runtime as maven


class MavenRuntimeTests(unittest.TestCase):
    def archive(self, work, extra=None):
        lock = maven.load_lock()
        path = work / lock["archive"]
        names = {"bin/mvn": b"upstream shell", "LICENSE": b"Apache and component terms",
                 "NOTICE": b"original notice", "lib/jakarta.annotation-api.license": b"EPL-2.0",
                 "lib/org.eclipse.sisu.inject.license": b"EPL", "lib/org.eclipse.sisu.plexus.license": b"EPL"}
        with tarfile.open(path, "w:gz") as package:
            for name, data in names.items():
                member = tarfile.TarInfo("apache-maven-3.10.1/" + name)
                member.size = len(data)
                member.mode = 0o444 if name == "NOTICE" else 0o755
                package.addfile(member, io.BytesIO(data))
            if extra:
                package.addfile(extra)
        data = path.read_bytes()
        lock["sha256"] = hashlib.sha256(data).hexdigest()
        lock["sha512"] = hashlib.sha512(data).hexdigest()
        return lock

    def test_both_hashes_precede_any_replacement(self):
        for algorithm in ("sha256", "sha512"):
            with self.subTest(algorithm=algorithm), tempfile.TemporaryDirectory() as temporary:
                work = Path(temporary)
                lock = self.archive(work)
                lock[algorithm] = "0" * len(lock[algorithm])
                original = work / "root" / lock["home"] / "bin/mvn"
                original.parent.mkdir(parents=True)
                original.write_bytes(b"installed")
                with self.assertRaisesRegex(ValueError, "checksum"):
                    maven.stage(work / "root", work, lock)
                self.assertEqual(original.read_bytes(), b"installed")

    def test_unsafe_late_member_cannot_partially_replace_runtime(self):
        for name, kind in (("apache-maven-3.10.1/../../outside", tarfile.REGTYPE),
                           ("/absolute", tarfile.REGTYPE), ("other/root", tarfile.REGTYPE),
                           ("apache-maven-3.10.1/alias", tarfile.SYMTYPE),
                           ("apache-maven-3.10.1/hardlink", tarfile.LNKTYPE)):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as temporary:
                work = Path(temporary)
                extra = tarfile.TarInfo(name)
                extra.type, extra.linkname = kind, "/outside"
                lock = self.archive(work, extra)
                with self.assertRaisesRegex(ValueError, "unsafe Maven"):
                    maven.stage(work / "root", work, lock)
                self.assertFalse((work / "root").exists())

    def test_unchanged_notices_manifest_and_source_only_project(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            lock = self.archive(work)
            root = work / "root"
            maven.stage(root, work, lock)
            maven.stage(root, work, lock)
            notice = root / lock["home"] / "NOTICE"
            self.assertEqual(notice.read_bytes(), b"original notice")
            self.assertEqual(notice.stat().st_mode & 0o777, 0o444)
            project = root / "apps/java/ledger-service"
            self.assertTrue((project / "pom.xml").is_file())
            self.assertFalse(list(project.rglob("*.class")) + list(project.rglob("*.jar")))
            with mock.patch.object(maven.jdk_runtime, "validate", return_value={}):
                self.assertTrue(maven.validate(root, lock)["unchanged_distribution"])
                notice.chmod(0o644)
                notice.write_text("changed")
                with self.assertRaisesRegex(ValueError, "content mismatch"):
                    maven.validate(root, lock)


if __name__ == "__main__":
    unittest.main()
