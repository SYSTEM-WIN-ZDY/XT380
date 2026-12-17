# SPDX-License-Identifier: Apache-2.0
"""Keep the upstream server intact and keep instance data out of installation."""
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

from tools import minecraft_runtime as minecraft


class MinecraftRuntimeTests(unittest.TestCase):
    def test_launcher_heap_defaults_custom_limits_and_argument_quoting(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            fake = work / 'java-capture'
            fake.write_text('#!/usr/bin/python3\nimport json,os,sys\n'
                            'with open(os.environ["MC_ARGV_CAPTURE"],"w") as f:\n'
                            ' json.dump({"argv":sys.argv[1:],"cwd":os.getcwd()},f)\n')
            fake.chmod(0o755)
            launcher = work / 'minecraft17'
            source = (minecraft.ROOT / 'resources/minecraft17/minecraft17').read_text()
            self.assertEqual(source.count('/usr/bin/java17'), 1)
            launcher.write_text(source.replace('/usr/bin/java17', shlex.quote(str(fake))))
            cases = [({}, '2g', '2g'), ({'MINECRAFT_MAX_HEAP':'1g'}, '1g', '1g'),
                     ({'MINECRAFT_MAX_HEAP':'2g','MINECRAFT_INITIAL_HEAP':'512m'}, '512m', '2g')]
            for index, (options, minimum, maximum) in enumerate(cases):
                with self.subTest(options=options):
                    capture = work / ('argv' + str(index) + '.json')
                    instance = work / ('instance with spaces ' + str(index))
                    env = {k:v for k,v in os.environ.items() if k not in
                           ['MINECRAFT_MAX_HEAP','MINECRAFT_INITIAL_HEAP','LD_PRELOAD']}
                    subprocess.run(['/usr/bin/bash', str(launcher), str(instance), '--port', '25566'],
                                   env={**env, **options, 'MC_ARGV_CAPTURE':str(capture)}, check=True)
                    result = json.loads(capture.read_text())
                    self.assertEqual(result['cwd'], str(instance))
                    self.assertEqual(result['argv'], ['-XX:+AlwaysPreTouch', '-Xms'+minimum, '-Xmx'+maximum,
                        '-Djava.security.egd=file:/dev/urandom', '-Djava.net.preferIPv4Stack=true',
                        '-jar', '/usr/share/minecraft/1.20.4/server.jar', 'nogui', '--port', '25566'])

    def fixture(self, work):
        lock = minecraft.load_lock()
        data = b"unchanged upstream server fixture"
        lock.update(size=len(data), sha1=hashlib.sha1(data).hexdigest(), sha256=hashlib.sha256(data).hexdigest())
        (work / lock["archive"]).write_bytes(data)
        return lock, data

    def test_failed_identity_does_not_replace_installed_server(self):
        for field in ("size", "sha1", "sha256"):
            with self.subTest(field=field), tempfile.TemporaryDirectory() as temporary:
                work = Path(temporary)
                lock, _ = self.fixture(work)
                installed = work / "root" / lock["home"] / "server.jar"
                installed.parent.mkdir(parents=True)
                installed.write_bytes(b"previous installed server")
                lock[field] = lock[field] + 1 if field == "size" else "0" * len(lock[field])
                with self.assertRaises(ValueError):
                    minecraft.stage(work / "root", work, lock)
                self.assertEqual(installed.read_bytes(), b"previous installed server")

    def test_stage_preserves_server_and_does_not_accept_terms_or_create_world(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            lock, data = self.fixture(work)
            root = work / "root"
            minecraft.stage(root, work, lock)
            minecraft.stage(root, work, lock)
            self.assertEqual((root / lock["home"] / "server.jar").read_bytes(), data)
            self.assertEqual((root / "usr/bin/minecraft17").stat().st_mode & 0o777, 0o755)
            self.assertFalse(list(root.rglob("eula.txt")) + list(root.rglob("server.properties")))
            self.assertFalse(list(root.rglob("world")))
            self.assertTrue(minecraft.validate(root, lock)["unchanged_server"])

    def test_verifier_rejects_modified_installed_jar(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            lock, data = self.fixture(work)
            root = work / "root"
            minecraft.stage(root, work, lock)
            (root / lock["home"] / "server.jar").write_bytes(b"X" + data[1:])
            with self.assertRaisesRegex(ValueError, "checksum"):
                minecraft.validate(root, lock)


if __name__ == "__main__":
    unittest.main()
