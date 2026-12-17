# SPDX-License-Identifier: Apache-2.0
"""Real disposable hybrid images: identity binding, symlinks and atomic failures.

Only first-party stdlib code is loaded. e2fsprogs, GPT fdisk and mtools execute
as independent host processes; their implementations are not linked or copied.
"""
from contextlib import ExitStack
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest
from unittest import mock
import uuid
import zlib


ROOT = Path(__file__).resolve().parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


images = load("bound_images", ROOT / "OpenXJ380/tools/make_disk_image.py")


def independent_crc32c(data):
    state = 0xffffffff
    for byte in data:
        state ^= byte
        for _ in range(8):
            state = (state >> 1) ^ (0x82f63b78 if state & 1 else 0)
    return state ^ 0xffffffff


def snapshot(tree):
    result = {}
    for path in sorted(tree.rglob("*")):
        name = str(path.relative_to(tree))
        if path.is_symlink():
            result[name] = ("symlink", os.readlink(path))
        elif path.is_file():
            result[name] = ("file", path.stat().st_mode, hashlib.sha256(path.read_bytes()).digest())
        else:
            result[name] = ("directory", path.stat().st_mode)
    return result


def read_gpt(image):
    with image.open("rb") as stream:
        stream.seek(512)
        header = stream.read(512)
        table_lba, count, width = struct.unpack_from("<QII", header, 72)
        stream.seek(table_lba * 512)
        table = stream.read(count * width)
    entries = []
    for offset in range(0, len(table), width):
        entry = table[offset:offset + width]
        if any(entry[:16]):
            entries.append({"type": uuid.UUID(bytes_le=entry[:16]), "guid": uuid.UUID(bytes_le=entry[16:32]),
                            "first": struct.unpack_from("<Q", entry, 32)[0],
                            "last": struct.unpack_from("<Q", entry, 40)[0]})
    return uuid.UUID(bytes_le=header[56:72]), entries


class BindingEncodingTests(unittest.TestCase):
    def setUp(self):
        self.identities = [uuid.UUID(value) for value in (
            "00112233-4455-4677-8899-aabbccddeeff", "10213243-5465-4768-899a-abbccddeeff0",
            "20314253-6475-4869-9aab-bccddeeff001", "30415263-7485-496a-abbc-cddeeff00112")]
        self.kernel = b"\x7fELF\x00XJ380 kernel\xff\x80"
        self.binding = images.root_binding(*self.identities, len(self.kernel), images.crc32c(self.kernel))

    def test_standard_crc_and_exact_serialized_offsets(self):
        self.assertEqual(images.crc32c(b"123456789"), 0xe3069283)
        self.assertEqual(images.crc32c(b""), 0)
        self.assertEqual(len(self.binding), 96)
        self.assertEqual(self.binding[:16], b"XJROOT01" + struct.pack("<II", 1, 96))
        for offset, identity in zip((16, 32, 48), self.identities):
            self.assertEqual(self.binding[offset:offset + 16], identity.bytes_le)
        self.assertEqual(self.binding[64:80], self.identities[3].bytes)
        self.assertEqual(struct.unpack_from("<Q", self.binding, 80)[0], len(self.kernel))
        self.assertEqual(struct.unpack_from("<I", self.binding, 88)[0], independent_crc32c(self.kernel))
        self.assertEqual(struct.unpack_from("<I", self.binding, 92)[0], independent_crc32c(self.binding[:92]))
        self.assertEqual(images.parse_root_binding(self.binding)["filesystem_uuid"], self.identities[3])

    def test_fat32_version_keeps_gpt_kernel_fields_and_checks_serial_padding(self):
        binding = bytearray(self.binding)
        struct.pack_into("<I", binding, 8, 2)
        binding[64:80] = struct.pack("<I", 0x12345678) + bytes(12)
        struct.pack_into("<I", binding, 92, images.crc32c(binding[:92]))
        decoded = images.parse_root_binding(binding)
        self.assertEqual(decoded["filesystem"], "fat32")
        self.assertEqual(decoded["volume_id"], 0x12345678)
        self.assertEqual(decoded["root_guid"], self.identities[1])
        self.assertIsNone(decoded["filesystem_uuid"])
        binding[68] = 1
        struct.pack_into("<I", binding, 92, images.crc32c(binding[:92]))
        with self.assertRaises(ValueError):
            images.parse_root_binding(binding)

    def test_every_descriptor_byte_corruption_and_invalid_fields(self):
        for offset in range(96):
            changed = bytearray(self.binding)
            changed[offset] ^= 0x80
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                images.parse_root_binding(changed)
        for value in (self.binding[:95], self.binding + b"\0", b""):
            with self.assertRaises(ValueError):
                images.parse_root_binding(value)
        mutations = [(8, struct.pack("<I", 2)), (12, struct.pack("<I", 95)), (80, bytes(8)),
                     (16, bytes(16)), (32, bytes(16)), (48, bytes(16)), (64, bytes(16)),
                     (48, self.identities[1].bytes_le)]
        for offset, value in mutations:
            changed = bytearray(self.binding)
            changed[offset:offset + len(value)] = value
            struct.pack_into("<I", changed, 92, independent_crc32c(changed[:92]))
            with self.subTest(offset=offset, value=value), self.assertRaises(ValueError):
                images.parse_root_binding(changed)

    def test_shared_boot_header_accepts_python_descriptor(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is needed for the production boot contract cross-check")
        with tempfile.TemporaryDirectory(prefix="xj380-binding-cross-") as directory:
            work = Path(directory)
            (work / "root.bin").write_bytes(self.binding)
            (work / "kernel.bin").write_bytes(self.kernel)
            source = work / "binding.cpp"
            source.write_text('''#include <cstdio>
#include <vector>
#include "efi/root_binding.h"
int main(int argc, char **argv) {
    if (argc != 3) return 1;
    XJ_ROOT_BINDING binding{};
    FILE *file = std::fopen(argv[1], "rb");
    if (!file || std::fread(&binding, 1, sizeof(binding), file) != sizeof(binding)) return 2;
    if (std::fgetc(file) != EOF || std::fclose(file)) return 3;
    file = std::fopen(argv[2], "rb");
    if (!file || std::fseek(file, 0, SEEK_END)) return 4;
    long size = std::ftell(file);
    if (size < 0 || std::fseek(file, 0, SEEK_SET)) return 5;
    std::vector<unsigned char> bytes(static_cast<size_t>(size));
    if (std::fread(bytes.data(), 1, bytes.size(), file) != bytes.size() || std::fclose(file)) return 6;
    return xj_root_binding_kernel_matches(&binding, bytes.data(), bytes.size()) ? 0 : 7;
}
''')
            binary = work / "binding"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-iquote",
                            str(ROOT / "OpenXJ380/include"), str(source), "-o", str(binary)], check=True)
            environment = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}
            subprocess.run([str(binary), str(work / "root.bin"), str(work / "kernel.bin")],
                           check=True, env=environment)
            (work / "kernel.bin").write_bytes(self.kernel[:-1] + b"!")
            self.assertEqual(subprocess.run([str(binary), str(work / "root.bin"), str(work / "kernel.bin")],
                                            env=environment).returncode, 7)


class HybridImageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for command in ("sgdisk", "mkfs.vfat", "mcopy", "mke2fs", "e2fsck", "debugfs"):
            if not shutil.which(command):
                raise unittest.SkipTest(f"{command} is needed for real hybrid tests")

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="xj380-hybrid-binding-")
        self.addCleanup(self.temporary.cleanup)
        self.work = Path(self.temporary.name)
        self.root = self.work / "staged root"
        self.kernel = bytes(range(256)) * 17 + b"\x7fELF exact kernel\x00"
        self.files = {"EFI/BOOT/BOOTX64.EFI": b"MZ EFI fixture", "system/kernel.krl": self.kernel,
                      "system/activept.cfk": b"", "config/README.md": b"root configuration guide\n",
                      "apps/private/application.elf": b"\x7fELF private application",
                      "system/resources/icon.bin": b"resource", "users/test/prefs": b"settings"}
        for name, content in self.files.items():
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(content)
        (self.root / "apps/relative").symlink_to("private/application.elf")
        (self.root / "apps/absolute").symlink_to("/apps/private/application.elf")
        (self.root / "apps/dangling").symlink_to("does-not-exist")
        self.image = self.work / "OS image.img"

    def extract_partition(self, entry, name):
        target = self.work / name
        with self.image.open("rb") as source, target.open("wb") as destination:
            source.seek(entry["first"] * 512)
            remaining = (entry["last"] - entry["first"] + 1) * 512
            while remaining:
                data = source.read(min(remaining, 4 * images.MIB))
                self.assertTrue(data)
                destination.write(data)
                remaining -= len(data)
        return target

    def esp_file(self, esp, name, target="readback.bin", *, check=True):
        destination = self.work / target
        process = subprocess.run(["mcopy", "-o", "-i", f"{self.image}@@{esp['first'] * 512}",
                                  f"::/{name}", str(destination)], capture_output=True)
        if not check:
            return process.returncode
        process.check_returncode()
        return destination.read_bytes()

    def assert_previous_image(self):
        self.assertEqual(self.image.read_bytes(), b"previous working image")
        self.assertEqual(list(self.work.glob(".OS image.img-*")), [])

    def test_real_guid_uuid_crc_kernel_binding_and_root_only_files(self):
        before = snapshot(self.root)
        images.build_image(self.root, self.image, filesystem="ext4", size_mib=128)
        self.assertEqual(snapshot(self.root), before)
        disk_guid, entries = read_gpt(self.image)
        self.assertEqual(len(entries), 2)
        root, esp = entries
        binding = self.esp_file(esp, images.ROOT_BINDING_PATH)
        decoded = images.parse_root_binding(binding)
        self.assertEqual(decoded["disk_guid"], disk_guid)
        self.assertEqual(decoded["root_guid"], root["guid"])
        self.assertEqual(decoded["esp_guid"], esp["guid"])
        self.assertEqual(root["type"], images.ROOT_TYPE_GUID)
        self.assertEqual(esp["type"], images.ESP_TYPE_GUID)
        identities = (disk_guid, root["guid"], esp["guid"], decoded["filesystem_uuid"])
        self.assertEqual(len(set(identities)), 4)
        self.assertTrue(all(identity.version == 4 for identity in identities))
        self.assertEqual(decoded["kernel_size"], len(self.kernel))
        self.assertEqual(decoded["kernel_crc32c"], independent_crc32c(self.kernel))
        self.assertEqual(self.esp_file(esp, "system/kernel.krl"), self.kernel)
        self.assertEqual(self.esp_file(esp, "EFI/BOOT/BOOTX64.EFI"), self.files["EFI/BOOT/BOOTX64.EFI"])
        for name in ("system/activept.cfk", "config/README.md", "apps/private/application.elf",
                     "system/resources/icon.bin", "users/test/prefs"):
            self.assertNotEqual(self.esp_file(esp, name, check=False), 0, name)
        esp_image = self.extract_partition(esp, "esp.img")
        images.verify_fat32(esp_image)
        copy_tree = self.work / "esp-tree"
        copy_tree.mkdir()
        subprocess.run(["mcopy", "-s", "-i", str(esp_image), "::*", str(copy_tree)],
                       check=True, capture_output=True)
        esp_names = {str(path.relative_to(copy_tree)).lower() for path in copy_tree.rglob("*") if path.is_file()}
        self.assertEqual(esp_names, {"efi/boot/bootx64.efi", "system/kernel.krl", "efi/xj380/root.bin"})
        root_image = self.extract_partition(root, "root.img")
        images.verify_ext4(root_image, decoded["filesystem_uuid"], 4)
        subprocess.run(["e2fsck", "-fn", str(root_image)], check=True, capture_output=True)
        with root_image.open("rb") as stream:
            stream.seek(1024 + 104)
            self.assertEqual(stream.read(16), decoded["filesystem_uuid"].bytes)
        for name, expected in self.files.items():
            actual = subprocess.run(["debugfs", "-R", f'cat /{name}', str(root_image)],
                                    check=True, capture_output=True)
            self.assertEqual(actual.stdout, expected, name)
        for name, target in (("relative", "private/application.elf"), ("absolute", "/apps/private/application.elf"),
                             ("dangling", "does-not-exist")):
            actual = subprocess.run(["debugfs", "-R", f"stat /apps/{name}", str(root_image)],
                                    check=True, capture_output=True)
            self.assertIn(b"Type: symlink", actual.stdout)
            self.assertIn(('Fast link dest: "' + target + '"').encode(), actual.stdout)

    def test_minimum_32mib_root_retains_modern_features_and_four_mib_journal(self):
        images.build_image(self.root, self.image, filesystem="ext4", size_mib=98)
        _, entries = read_gpt(self.image)
        root, esp = entries
        self.assertEqual((root["last"] - root["first"] + 1) * 512, 32 * images.MIB)
        binding = images.parse_root_binding(self.esp_file(esp, images.ROOT_BINDING_PATH))
        partition = self.extract_partition(root, "root.img")
        images.verify_ext4(partition, binding["filesystem_uuid"], 4)
        subprocess.run(["e2fsck", "-fn", str(partition)], check=True, capture_output=True)

    def test_actual_large_sparse_mkfs_uses_32mib_journal_and_bounded_groups(self):
        partition = self.work / "large-root.img"
        size_mib, identity = 2112, uuid.uuid4()
        images.create_file(partition, size_mib * images.MIB)
        journal = images.journal_size_mib(size_mib)
        self.assertEqual(journal, 32)
        subprocess.run(["mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-I", "256", "-U", str(identity),
                        "-J", f"size={journal}", "-O", images.EXT4_FEATURES, "-E",
                        "lazy_itable_init=0,lazy_journal_init=0,root_owner=0:0", "-d", str(self.root), str(partition)],
                       check=True)
        images.verify_ext4(partition, identity, journal)
        subprocess.run(["e2fsck", "-fn", str(partition)], check=True, capture_output=True)
        with partition.open("rb") as stream:
            stream.seek(1024)
            superblock = stream.read(1024)
            blocks = struct.unpack_from("<I", superblock, 4)[0]
            per_group = struct.unpack_from("<I", superblock, 32)[0]
            groups = (blocks + per_group - 1) // per_group
            self.assertLessEqual(groups, 128)
            stream.seek(4096)
            descriptors = stream.read(groups * 64)
        # Fully initialized inode tables; uninitialized bitmap flags are legal
        # and remain enabled, as in the runtime-tested modern feature set.
        self.assertTrue(all(struct.unpack_from("<H", descriptors, group * 64 + 18)[0] & 4
                            for group in range(groups)))

    def test_each_tool_failure_preserves_original_and_staging(self):
        before = snapshot(self.root)
        execute = images.run
        phases = ("mkfs-root", "fsck", "root-readback", "mkfs-esp", "populate-esp", "binding-readback", "gpt-verify")
        for phase in phases:
            self.image.write_bytes(b"previous working image")

            def fail(arguments, sudo=None):
                command = arguments[0]
                selected = ((phase == "mkfs-root" and command == "mke2fs") or
                            (phase == "fsck" and command == "e2fsck") or
                            (phase == "root-readback" and command == "debugfs") or
                            (phase == "mkfs-esp" and command == "mkfs.vfat") or
                            (phase == "populate-esp" and command == "mcopy" and "-s" in arguments) or
                            (phase == "binding-readback" and command == "mcopy" and
                             f"::/{images.ROOT_BINDING_PATH}" in arguments) or
                            (phase == "gpt-verify" and command == "sgdisk" and "--verify" in arguments))
                if selected:
                    raise subprocess.CalledProcessError(1, arguments)
                return execute(arguments, sudo)

            with self.subTest(phase=phase), mock.patch.object(images, "run", side_effect=fail):
                with self.assertRaises(subprocess.CalledProcessError):
                    images.build_image(self.root, self.image, filesystem="ext4", size_mib=98)
            self.assert_previous_image()
            self.assertEqual(snapshot(self.root), before)

    def test_kernel_changed_during_population_is_rejected(self):
        self.image.write_bytes(b"previous working image")
        execute = images.run

        def mutate_before_mkfs(arguments, sudo=None):
            if arguments[0] == "mke2fs":
                (self.root / "system/kernel.krl").write_bytes(self.kernel + b"changed")
            return execute(arguments, sudo)

        with mock.patch.object(images, "run", side_effect=mutate_before_mkfs):
            with self.assertRaisesRegex(ValueError, "different kernels"):
                images.build_image(self.root, self.image, filesystem="ext4", size_mib=98)
        self.assert_previous_image()

    def test_esp_readback_corruption_is_rejected(self):
        self.image.write_bytes(b"previous working image")
        execute = images.run

        def corrupt_readback(arguments, sudo=None):
            result = execute(arguments, sudo)
            if arguments[0] == "mcopy" and f"::/{images.ROOT_BINDING_PATH}" in arguments:
                target = Path(arguments[-1])
                data = bytearray(target.read_bytes())
                data[32] ^= 1
                target.write_bytes(data)
            return result

        with mock.patch.object(images, "run", side_effect=corrupt_readback):
            with self.assertRaisesRegex(ValueError, "readback differs"):
                images.build_image(self.root, self.image, filesystem="ext4", size_mib=98)
        self.assert_previous_image()

    def test_capacity_and_final_replace_failure_preserve_original(self):
        self.image.write_bytes(b"previous working image")
        oversized = self.root / "apps/too-large"
        with oversized.open("wb") as stream:
            for _ in range(33):
                stream.write(b"X" * images.MIB)
        with self.assertRaises(subprocess.CalledProcessError):
            images.build_image(self.root, self.image, filesystem="ext4", size_mib=98)
        self.assert_previous_image()
        oversized.unlink()
        before = snapshot(self.root)
        with mock.patch.object(images.os, "replace", side_effect=OSError("injected replace failure")):
            with self.assertRaisesRegex(OSError, "injected replace"):
                images.build_image(self.root, self.image, filesystem="ext4", size_mib=98)
        self.assert_previous_image()
        self.assertEqual(snapshot(self.root), before)

    def test_malformed_actual_gpt_identity_is_rejected_even_with_valid_crcs(self):
        images.build_image(self.root, self.image, filesystem="ext4", size_mib=98)
        disk_guid, entries = read_gpt(self.image)
        binding = images.parse_root_binding(self.esp_file(entries[1], images.ROOT_BINDING_PATH))
        identities = {"disk": disk_guid, "root": entries[0]["guid"], "esp": entries[1]["guid"]}
        layout = images.partition_layout("ext4", 98)
        images.verify_gpt(self.image, layout, identities)
        changed_guid = uuid.uuid4()
        with self.image.open("r+b") as stream:
            for lba in (1, self.image.stat().st_size // 512 - 1):
                stream.seek(lba * 512)
                header = bytearray(stream.read(512))
                table_lba, count, width = struct.unpack_from("<QII", header, 72)
                stream.seek(table_lba * 512)
                table = bytearray(stream.read(count * width))
                table[16:32] = changed_guid.bytes_le
                struct.pack_into("<I", header, 88, zlib.crc32(table) & 0xffffffff)
                struct.pack_into("<I", header, 16, 0)
                header_size = struct.unpack_from("<I", header, 12)[0]
                struct.pack_into("<I", header, 16, zlib.crc32(header[:header_size]) & 0xffffffff)
                stream.seek(table_lba * 512)
                stream.write(table)
                stream.seek(lba * 512)
                stream.write(header)
        subprocess.run(["sgdisk", "--verify", str(self.image)], check=True, capture_output=True)
        self.assertEqual(binding["root_guid"], entries[0]["guid"])
        with self.assertRaisesRegex(ValueError, "identity/range mismatch"):
            images.verify_gpt(self.image, layout, identities)

    def test_symlink_boot_inputs_and_output_aliases_reject_before_io(self):
        self.image.write_bytes(b"previous working image")
        kernel = self.root / "system/kernel.krl"
        moved = self.work / "real-kernel"
        kernel.rename(moved)
        kernel.symlink_to(moved)
        with mock.patch.object(images, "run") as execute:
            with self.assertRaisesRegex(ValueError, "symlinks"):
                images.build_image(self.root, self.image, filesystem="ext4", size_mib=98)
            execute.assert_not_called()
        self.assert_previous_image()
        kernel.unlink()
        moved.rename(kernel)
        alias = self.work / "stage-alias"
        alias.symlink_to(self.root, target_is_directory=True)
        with mock.patch.object(images, "run") as execute:
            with self.assertRaisesRegex(ValueError, "outside"):
                images.build_image(self.root, alias / "nested.img", filesystem="ext4", size_mib=98)
            with self.assertRaisesRegex(ValueError, "1 TiB"):
                images.build_image(self.root, self.image, filesystem="ext4",
                                   size_mib=images.NATIVE_MAX_ROOT_BYTES // images.MIB + 67)
            execute.assert_not_called()
        self.assert_previous_image()


class StagingSymlinkPolicyTests(unittest.TestCase):
    def test_both_stagers_flatten_only_fat32(self):
        for prefix in (ROOT, ROOT / "OpenXJ380"):
            staging = load("symlink_staging_" + prefix.name, prefix / "tools/ninja_build.py")
            with ExitStack() as stack:
                for name in ("stage_base", "cp", "copy_system_apps", "stage_linux_compat", "copy_common_assets",
                             "copy_modules", "copy_license_material", "mkdir", "cp_glob", "copy_stardust_examples", "run",
                             "stage_native_environment"):
                    if hasattr(staging, name):
                        stack.enter_context(mock.patch.object(staging, name))
                flatten = stack.enter_context(mock.patch.object(staging, "fix_links"))
                target = Path("/tmp/only-mocked-stage")
                staging.stage_full_system(target, include_linux_compat=True)
                flatten.assert_not_called()
                staging.stage_full_system(target, include_linux_compat=True, filesystem="ext4")
                flatten.assert_not_called()
                staging.stage_full_system(target, include_linux_compat=False, filesystem="fat32")
                flatten.assert_called_once_with(target)
                with self.assertRaises(ValueError):
                    staging.stage_full_system(target, include_linux_compat=False, filesystem="unknown")


if __name__ == "__main__":
    unittest.main()
