# SPDX-License-Identifier: Apache-2.0
"""Exercise the pinned client closure, platform selection and complete-asset gate."""
import copy
import hashlib
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest import mock
import urllib.error

from tools import minecraft_client_runtime as client


def identity(data, url="https://example.invalid/object"):
    return {"url": url, "size": len(data), "sha1": hashlib.sha1(data).hexdigest(),
            "sha256": hashlib.sha256(data).hexdigest()}


class MinecraftClientRuntimeTests(unittest.TestCase):
    def fixture(self, cache):
        lock = client.load_lock()
        objects = {}

        def library(name, rules=None):
            relative = "example/" + name + ".jar"
            payload = ("unchanged library " + name).encode()
            target = cache / "libraries" / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(payload)
            spec = identity(payload, "https://libraries.minecraft.net/" + relative)
            spec["path"] = relative
            item = {"name": name, "downloads": {"artifact": spec}}
            if rules is not None:
                item["rules"] = rules
            return item

        asset = b"unchanged original asset"
        checksum = hashlib.sha1(asset).hexdigest()
        asset_path = "assets/objects/" + checksum[:2] + "/" + checksum
        objects["sound/example.ogg"] = {"hash": checksum, "size": len(asset)}
        objects["sound/alias.ogg"] = {"hash": checksum, "size": len(asset)}
        index = json.dumps({"objects": objects}).encode()
        target = cache / "assets/indexes/12.json"
        target.parent.mkdir(parents=True)
        target.write_bytes(index)
        target = cache / asset_path
        target.parent.mkdir(parents=True)
        target.write_bytes(asset)
        jar = b"unchanged original Minecraft client"
        (cache / "client.jar").write_bytes(jar)
        client_spec = identity(jar)
        client_spec["url"] = "https://piston-data.mojang.com/v1/objects/" + client_spec["sha1"] + "/client.jar"
        index_spec = identity(index)
        index_spec.update(id="12", totalSize=len(asset) * 2)
        index_spec["url"] = "https://piston-meta.mojang.com/v1/packages/" + index_spec["sha1"] + "/12.json"
        metadata = {"id": "1.20.4", "javaVersion": {"majorVersion": 17},
                    "mainClass": "net.minecraft.client.main.Main", "downloads": {"client": client_spec},
                    "assetIndex": index_spec, "libraries": [library("common"), library("linux", [
                        {"action": "allow", "os": {"name": "linux"}}]), library("windows", [
                        {"action": "allow", "os": {"name": "windows"}}])]}
        self.write_metadata(cache, lock, metadata)
        return lock, metadata, asset_path

    def write_metadata(self, cache, lock, metadata):
        payload = json.dumps(metadata).encode()
        (cache / "version.json").write_bytes(payload)
        lock["metadata"] = identity(payload)

    def test_profile_lock_and_invalid_metadata_pin(self):
        original = client.load_lock()
        self.assertEqual(original["java_major"], 17)
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "lock.json"
            for field, value in (("sha256", "0" * 63 + "x"), ("url", "https://mirror.invalid/version.json"),
                                 ("size", -1)):
                lock = copy.deepcopy(original)
                lock["metadata"][field] = value
                path.write_text(json.dumps(lock))
                with self.subTest(field=field), self.assertRaises(ValueError):
                    client.load_lock(path)

    def test_linux_rules_preserve_last_matching_action(self):
        self.assertTrue(client.allowed_library({}))
        self.assertFalse(client.allowed_library({"rules": []}))
        rules = [{"action": "allow"}, {"action": "disallow", "os": {"name": "linux"}},
                 {"action": "allow", "os": {"name": "linux", "arch": "x86_64"}}]
        self.assertTrue(client.allowed_library({"rules": rules}))
        self.assertFalse(client.allowed_library({"rules": rules[:-1]}))
        self.assertFalse(client.allowed_library({"rules": [{"action": "allow", "os": {"arch": "arm64"}}]}))
        for rule in ({"action": "skip"}, {"action": "allow", "features": {}},
                     {"action": "allow", "os": {"version": ".*"}}):
            with self.subTest(rule=rule), self.assertRaises(ValueError):
                client.allowed_library({"rules": [rule]})

    def test_exact_closure_asset_deduplication_and_no_user_state(self):
        with tempfile.TemporaryDirectory() as temporary:
            cache = Path(temporary) / "cache"
            cache.mkdir()
            lock, _, _ = self.fixture(cache)
            planned = client.plan(cache, lock)
            self.assertEqual(planned["library_count"], 2)
            self.assertEqual(len(client.asset_files(cache, planned)), 1)
            root = Path(temporary) / "root"
            first = client.stage(root, cache, lock)
            self.assertEqual(client.stage(root, cache, lock), first)
            self.assertEqual(client.verify(root, cache, lock), first)
            self.assertTrue(first["assets_complete"] and first["unchanged_client"])
            self.assertFalse((root / lock["home"] / "libraries/example/windows.jar").exists())
            self.assertFalse((root / "users").exists())
            self.assertFalse(list(root.rglob("eula.txt")) + list(root.rglob("launcher_accounts.json")))

    def test_missing_or_corrupt_assets_fail_before_replacing_installation(self):
        for corrupt in (False, True):
            with self.subTest(corrupt=corrupt), tempfile.TemporaryDirectory() as temporary:
                cache = Path(temporary) / "cache"
                cache.mkdir()
                lock, _, asset = self.fixture(cache)
                root = Path(temporary) / "root"
                client.stage(root, cache, lock)
                sentinel = root / lock["home"] / "client.jar"
                sentinel.write_bytes(b"previous installation")
                if corrupt:
                    data = (cache / asset).read_bytes()
                    (cache / asset).write_bytes(b"X" + data[1:])
                else:
                    (cache / asset).unlink()
                with self.assertRaises((ValueError, FileNotFoundError)):
                    client.stage(root, cache, lock)
                self.assertEqual(sentinel.read_bytes(), b"previous installation")

    def test_modified_jar_and_forged_manifest_cannot_override_upstream_hash(self):
        with tempfile.TemporaryDirectory() as temporary:
            cache = Path(temporary) / "cache"
            cache.mkdir()
            lock, _, _ = self.fixture(cache)
            root = Path(temporary) / "root"
            record = client.stage(root, cache, lock)
            installed = root / lock["home"] / "client.jar"
            payload = installed.read_bytes()
            changed = b"X" + payload[1:]
            installed.write_bytes(changed)
            record["files"]["/" + lock["home"] + "/client.jar"] = hashlib.sha256(changed).hexdigest()
            (root / client.MANIFEST).write_text(json.dumps(record))
            with self.assertRaisesRegex(ValueError, "checksum"):
                client.verify(root, cache, lock)

    def test_bootstrap_fetch_reports_missing_assets_without_claiming_complete(self):
        with tempfile.TemporaryDirectory() as temporary:
            cache = Path(temporary)
            lock, _, asset = self.fixture(cache)
            (cache / asset).unlink()
            with mock.patch.object(client, "fetch_file", wraps=client.fetch_file) as fetched:
                record = client.fetch(cache, lock, bootstrap_only=True)
            self.assertFalse(record["assets_fetched"])
            self.assertEqual(record["asset_objects"], 1)
            self.assertNotIn(asset, [call.args[1] for call in fetched.call_args_list])
            self.assertFalse((cache / asset).exists())

    def test_classpath_and_source_notices_are_verified(self):
        for name in ("classpath.txt", "SOURCE.md"):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as temporary:
                cache = Path(temporary) / "cache"
                cache.mkdir()
                lock, _, _ = self.fixture(cache)
                root = Path(temporary) / "root"
                client.stage(root, cache, lock)
                path = root / (lock["home"] + "/classpath.txt" if name == "classpath.txt" else
                               "system/licenses/minecraft-client17/SOURCE.md")
                path.write_bytes(b"tampered")
                with self.assertRaises(ValueError):
                    client.verify(root, cache, lock)

    def test_launcher_content_mode_and_manifest_are_verified(self):
        for kind in ("content", "mode", "manifest"):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as temporary:
                cache = Path(temporary) / "cache"
                cache.mkdir()
                lock, _, _ = self.fixture(cache)
                root = Path(temporary) / "root"
                record = client.stage(root, cache, lock)
                launcher = root / "usr/bin/minecraft-client17"
                if kind == "content":
                    launcher.write_bytes(b"tampered")
                elif kind == "mode":
                    launcher.chmod(0o644)
                else:
                    record["launcher_files"]["/usr/bin/minecraft-client17"] = "0" * 64
                    (root / client.MANIFEST).write_text(json.dumps(record))
                with self.assertRaisesRegex(ValueError, "launcher"):
                    client.verify(root, cache, lock)

    def test_bad_version_library_path_or_mirror_and_duplicate_rejected(self):
        for kind in ("pin", "entry", "path", "mirror", "duplicate"):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as temporary:
                cache = Path(temporary)
                lock, metadata, _ = self.fixture(cache)
                if kind == "entry":
                    metadata["mainClass"] = "another.Main"
                elif kind == "path":
                    metadata["libraries"][0]["downloads"]["artifact"]["path"] = "../escape.jar"
                elif kind == "mirror":
                    metadata["libraries"][0]["downloads"]["artifact"]["url"] = "https://mirror.invalid/a.jar"
                elif kind == "duplicate":
                    metadata["libraries"].append(metadata["libraries"][0])
                self.write_metadata(cache, lock, metadata)
                if kind == "pin":
                    (cache / "version.json").write_bytes(b"X" + (cache / "version.json").read_bytes()[1:])
                with self.assertRaises(ValueError):
                    client.plan(cache, lock)

    def test_failed_download_retains_previous_file_and_cleans_temporary(self):
        payload = b"expected original payload"
        for downloaded in (payload[:-1], b"X" + payload[1:], payload + b"x"):
            with self.subTest(length=len(downloaded)), tempfile.TemporaryDirectory() as temporary:
                cache = Path(temporary)
                old = cache / "client.jar"
                old.write_bytes(b"keep previous cache")
                with mock.patch.object(client.urllib.request, "urlopen", return_value=io.BytesIO(downloaded)):
                    with self.assertRaises(ValueError):
                        client.fetch_file(cache, "client.jar", identity(payload))
                self.assertEqual(old.read_bytes(), b"keep previous cache")
                self.assertEqual([p.name for p in cache.iterdir()], ["client.jar"])

    def test_transient_transport_failure_retries_same_official_input(self):
        payload = b"unchanged payload after reconnect"
        with tempfile.TemporaryDirectory() as temporary:
            cache = Path(temporary)
            with mock.patch.object(client.urllib.request, "urlopen", side_effect=[
                    urllib.error.URLError("TLS EOF"), io.BytesIO(payload)]) as opened, \
                    mock.patch.object(client.time, "sleep"):
                target = client.fetch_file(cache, "client.jar", identity(payload))
            self.assertEqual(target.read_bytes(), payload)
            self.assertEqual(opened.call_count, 2)
            self.assertEqual(opened.call_args_list[0], opened.call_args_list[1])
            self.assertEqual(len(list(cache.iterdir())), 1)

    def test_permanent_http_error_is_not_retried_or_replaced(self):
        with tempfile.TemporaryDirectory() as temporary:
            cache = Path(temporary)
            old = cache / "client.jar"
            old.write_bytes(b"previous cache")
            with mock.patch.object(client.urllib.request, "urlopen", side_effect=urllib.error.HTTPError(
                    "https://example.invalid/object", 404, "not found", None, None)) as opened:
                with self.assertRaises(urllib.error.HTTPError):
                    client.fetch_file(cache, "client.jar", identity(b"new original"))
            self.assertEqual(opened.call_count, 1)
            self.assertEqual(old.read_bytes(), b"previous cache")
            self.assertEqual(len(list(cache.iterdir())), 1)

    def test_unsafe_paths_rejected(self):
        for name in ("", ".", "../escape", "/absolute", "a/../b", "a\\b", "a:b", "a\nfile", "a//b"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                client.safe_name(name)


if __name__ == "__main__":
    unittest.main()
