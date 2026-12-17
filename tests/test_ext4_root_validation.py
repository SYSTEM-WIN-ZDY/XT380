# SPDX-License-Identifier: Apache-2.0
"""Real ext4/JBD2 fixtures prove root checks precede all replay/clear writes."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"


def command(*arguments, **options):
    environment = dict(os.environ, E2FSPROGS_FAKE_TIME="1730000000")
    environment.update(options.pop("env", {}))
    result = subprocess.run(list(map(str, arguments)), capture_output=True, env=environment, **options)
    if (result.returncode and arguments[0] == "mke2fs" and
            b"Invalid filesystem option set: ^orphan_file" in result.stderr):
        # Older e2fsprogs has no orphan_file feature at all, so its absence
        # already supplies the exact profile requested by this fixture.
        compatible = list(arguments)
        position = compatible.index("^orphan_file")
        assert compatible[position - 1] == "-O"
        del compatible[position - 1:position + 1]
        result = subprocess.run(list(map(str, compatible)), capture_output=True, env=environment, **options)
    if result.returncode:
        raise AssertionError(f"{arguments}: {result.returncode}\n{result.stdout!r}\n{result.stderr!r}")
    return result


def crc32c(data, state=0xffffffff):
    for value in data:
        state ^= value
        for _ in range(8):
            state = (state >> 1) ^ (0x82f63b78 if state & 1 else 0)
    return state


class Ext4RootValidationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-ext4-root-validation-")
        cls.work = Path(cls.temporary.name)
        source = (CORE / "ext4.cpp").read_text()
        start = source.index("struct RootValidation\n")
        end = source.index("static vfs_node_t open_mount_device(", start)
        (cls.work / "root_validator_production.inc").write_text(source[start:end])
        cls.binary = cls.work / "root-validation"
        units = ["native.cpp", "journal.cpp", "write.cpp", "directory_index.cpp", "directory_hash.cpp",
                 "mapping.cpp", "orphan.cpp", "xattr.cpp", "attributes.cpp", "namespace.cpp"]
        command("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", cls.work,
                *(CORE / name for name in units), ROOT / "tests/ext4_root_validation_harness.cpp", "-o", cls.binary)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.counter = 0
        cls.fixtures = {}

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def unique(self, name):
        type(self).counter += 1
        return self.work / f"{self.counter}-{name}"

    def clean_fixture(self, block):
        if block in self.fixtures:
            return self.fixtures[block]
        directory = self.unique(f"clean-{block}")
        directory.mkdir()
        files = directory / "files"
        (files / "system").mkdir(parents=True)
        old = bytes((i * 31 + 19) % 251 + 1 for i in range(2 * block - 61))
        new = b"\xc0\x3b\x39\x98" + bytes((i * 79 + 7) % 251 + 1 for i in range(2 * block - 17))
        (files / "system/kernel.krl").write_bytes(old)
        (files / "victim").write_bytes(bytes([0x5a]) * (3 * block + 70))
        image = directory / "clean.img"
        with image.open("wb") as stream:
            stream.truncate(48 * 1024 * 1024)
        command("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", "256", "-O", "^orphan_file",
                "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", files, image)
        stats = command("debugfs", "-R", "stat /system/kernel.krl", image).stdout.decode()
        inode = int(re.search(r"Inode:\s*(\d+)", stats).group(1))
        blocks = list(map(int, command("debugfs", "-R", "blocks /system/kernel.krl", image).stdout.split()))
        self.assertEqual(len(blocks), 2)
        with image.open("rb") as stream:
            stream.seek(1024)
            superblock = stream.read(1024)
            per_group, = struct.unpack_from("<I", superblock, 0x28)
            wide = struct.unpack_from("<I", superblock, 0x60)[0] & 0x80
            descriptor_size = struct.unpack_from("<H", superblock, 0xfe)[0] if wide else 32
            first_data, = struct.unpack_from("<I", superblock, 0x14)
            stream.seek((first_data + 1) * block + (inode - 1) // per_group * descriptor_size)
            descriptor = stream.read(descriptor_size)
            table, = struct.unpack_from("<I", descriptor, 8)
            if wide:
                table |= struct.unpack_from("<I", descriptor, 0x28)[0] << 32
            inode_size, = struct.unpack_from("<H", superblock, 0x58)
            inode_address = table * block + (inode - 1) % per_group * inode_size
        self.check_image(image, old)
        result = image, old, new, blocks, inode_address
        self.fixtures[block] = result
        return result

    def binding(self, image, payload, corruption=None):
        with image.open("rb") as stream:
            stream.seek(1024 + 0x68)
            uuid = stream.read(16)
        data = bytearray(96)
        data[:8] = b"XJROOT01"
        struct.pack_into("<II", data, 8, 1, 96)
        data[16:64] = bytes(range(16, 64))
        data[64:80] = uuid
        struct.pack_into("<QI", data, 80, len(payload), crc32c(payload) ^ 0xffffffff)
        if corruption == "uuid":
            data[64] ^= 1
        elif corruption == "size":
            data[80] ^= 1
        elif corruption == "crc":
            data[88] ^= 1
        struct.pack_into("<I", data, 92, crc32c(data[:92]) ^ 0xffffffff)
        path = self.unique("binding.bin")
        path.write_bytes(data)
        return path

    def invoke(self, mode, image, payload, corruption=None):
        output = self.unique("output.img")
        binding = self.binding(image, payload, corruption)
        result = command(self.binary, mode, image, output, binding, env=self.environment, timeout=60)
        if mode in ("reject", "reject-structural", "read-cuts", "missing-kernel", "esp-reject"):
            self.assertEqual(output.read_bytes(), image.read_bytes())
        return output, result.stdout

    def check_image(self, image, expected):
        result = subprocess.run(["e2fsck", "-fn", str(image)], capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(command("debugfs", "-R", "cat /system/kernel.krl", image).stdout, expected)

    def mark_dirty(self, image):
        with image.open("r+b") as stream:
            stream.seek(1024)
            superblock = bytearray(stream.read(1024))
            struct.pack_into("<I", superblock, 0x60, struct.unpack_from("<I", superblock, 0x60)[0] | 4)
            struct.pack_into("<I", superblock, 1020, crc32c(superblock[:1020]))
            stream.seek(1024)
            stream.write(superblock)
        return superblock

    def journal_mapping(self, image, count=20):
        script = self.unique("bmap.txt")
        script.write_text("".join(f"bmap <8> {i}\n" for i in range(count)))
        output = command("debugfs", "-f", script, image).stdout.decode()
        result = [int(line) for line in output.splitlines() if line.strip().isdigit()]
        self.assertEqual(len(result), count)
        return result

    def linux_journal(self, image, block, transactions, version):
        script = self.unique("journal.txt")
        lines = [f"journal_open -c -v {version}"]
        for targets, payload, revokes, uncommitted in transactions:
            path = self.unique("afterimages.bin")
            path.write_bytes(payload)
            arguments = ""
            if targets:
                arguments += " -b " + ",".join(map(str, targets))
                self.assertEqual(len(payload), len(targets) * block)
            if revokes:
                arguments += " -r " + ",".join(map(str, revokes))
            if uncommitted:
                arguments += " -c"
            lines.append(f"journal_write{arguments} {path}")
        lines.append("journal_close")
        script.write_text("\n".join(lines) + "\n")
        result = command("debugfs", "-w", "-f", script, image)
        self.assertNotIn(b"Cannot", result.stderr)
        mapping = self.journal_mapping(image, 1)
        with image.open("rb") as stream:
            stream.seek(mapping[0] * block + 0x28)
            features, = struct.unpack(">I", stream.read(4))
        self.assertTrue(features & (8 if version == 2 else 16), hex(features))

    def dirty_fixture(self, kind, block=4096, version=3, torn=False, timestamp_change=False, geometry_change=False):
        clean, old, new, data_blocks, inode_address = self.clean_fixture(block)
        image = self.unique(f"dirty-{kind}-{block}-v{version}.img")
        shutil.copyfile(clean, image)
        if kind not in ("empty", "stale", "zero-start"):
            enable = self.unique("enable-checksums.txt")
            enable.write_text(f"journal_open -c -v {version}\njournal_close\n")
            command("debugfs", "-w", "-f", enable, image)
        dirty_super = self.mark_dirty(image)
        if timestamp_change:
            # A partly checkpointed home may already carry the high timestamp
            # byte while the final committed log carries the older/past value.
            dirty_super[0x274] = 1
            struct.pack_into("<I", dirty_super, 1020, crc32c(dirty_super[:1020]))
            with image.open("r+b") as stream:
                stream.seek(1024)
                stream.write(dirty_super)
        if kind in ("empty", "stale", "zero-start"):
            mapping = self.journal_mapping(image)
            with image.open("r+b") as stream:
                stream.seek(mapping[0] * block)
                journal = bytearray(stream.read(block))
                sequence = struct.unpack_from(">I", journal, 24)[0]
                struct.pack_into(">I", journal, 28, 0 if kind == "zero-start" else 1)
                stream.seek(mapping[0] * block)
                stream.write(journal)
                first = bytearray(block)
                if kind == "stale":
                    struct.pack_into(">III", first, 0, 0xc03b3998, 1, (sequence - 1) & 0xffffffff)
                stream.seek(mapping[1] * block)
                stream.write(first)
            return image, old, new
        after = self.unique("after.img")
        shutil.copyfile(clean, after)
        command("debugfs", "-w", "-R", f"sif /system/kernel.krl size {len(new)}", after)
        with after.open("r+b") as stream:
            for index, physical in enumerate(data_blocks):
                stream.seek(physical * block)
                stream.write(new[index * block:(index + 1) * block].ljust(block, b"\0"))
            stream.seek(1024)
            after_super = bytearray(dirty_super)
            if timestamp_change:
                after_super[0x274] = 0
                struct.pack_into("<I", after_super, 0x30, 1730000017)
            if geometry_change:
                after_super[4] ^= 1
            struct.pack_into("<I", after_super, 1020, crc32c(after_super[:1020]))
            stream.write(after_super)
            targets = data_blocks + [inode_address // block, 1024 // block]
            payload = bytearray()
            for physical in targets:
                stream.seek(physical * block)
                payload += stream.read(block)
        if kind == "revoked":
            targets = data_blocks
            transactions = [(targets, payload[:len(targets) * block], [], False), ([], b"", targets, False)]
        else:
            transactions = [(targets, payload, [], kind == "uncommitted")]
        self.linux_journal(image, block, transactions, version)
        if kind == "torn-commit":
            mapping = self.journal_mapping(image)
            with image.open("r+b") as stream:
                found = False
                for physical in mapping[1:]:
                    stream.seek(physical * block)
                    header = stream.read(12)
                    if struct.unpack(">II", header[:8]) == (0xc03b3998, 2):
                        stream.seek(physical * block + 16)
                        value = stream.read(1)[0]
                        stream.seek(-1, 1)
                        stream.write(bytes([value ^ 1]))
                        found = True
                        break
                self.assertTrue(found)
        if torn:
            with image.open("r+b") as stream:
                # Home size/checksum and mutable super counters/checksum are
                # independently torn. The committed strict overlay repairs both.
                for position in (inode_address + 4, inode_address + 0x7c, 1024 + 0xc, 1024 + 0x3fc):
                    stream.seek(position)
                    value = stream.read(1)[0]
                    stream.seek(-1, 1)
                    stream.write(bytes([value ^ 0x5a]))
        return image, old, new

    def test_clean_identity_and_content_rejections_precede_flush(self):
        for block in (1024, 2048, 4096):
            image, old, _, _, _ = self.clean_fixture(block)
            for corruption in ("uuid", "size", "crc"):
                with self.subTest(block=block, corruption=corruption):
                    _, output = self.invoke("reject", image, old, corruption)
                    self.assertIn(b"before writes/flushes", output)
            accepted, _ = self.invoke("accept", image, old)
            self.check_image(accepted, old)

    def test_dirty_final_view_identity_checked_before_first_replay_write(self):
        for block in (1024, 2048, 4096):
            for version in (2, 3):
                with self.subTest(block=block, version=version):
                    image, old, new = self.dirty_fixture("pending", block, version)
                    self.invoke("reject", image, old)
                    native, _ = self.invoke("accept", image, new)
                    self.check_image(native, new)
                    linux = self.unique("linux-replayed.img")
                    shutil.copyfile(image, linux)
                    result = subprocess.run(["e2fsck", "-fy", str(linux)], capture_output=True)
                    self.assertIn(result.returncode, (0, 1), result.stdout + result.stderr)
                    self.check_image(linux, new)

    def test_torn_home_metadata_is_validated_through_committed_overlay(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                image, old, new = self.dirty_fixture("pending", block, 3, torn=True)
                self.invoke("reject", image, old)
                output, _ = self.invoke("accept", image, new)
                self.check_image(output, new)

    def test_empty_stale_uncommitted_revoked_views_validate_before_clear(self):
        for kind in ("zero-start", "empty", "stale", "uncommitted", "torn-commit", "revoked"):
            with self.subTest(kind=kind):
                image, old, new = self.dirty_fixture(kind)
                self.invoke("reject", image, new)
                output, _ = self.invoke("accept", image, old)
                self.check_image(output, old)
                legacy, _ = self.invoke("legacy-api", image, new)
                self.check_image(legacy, old)

    def test_validator_read_failures_preserve_clean_and_dirty_media(self):
        clean, old, _, _, _ = self.clean_fixture(4096)
        _, output = self.invoke("read-cuts", clean, old)
        self.assertIn(b"validator read cuts rejected with zero writes/flushes", output)
        self.assertRegex(output, rb"all [1-9][0-9]* validator read cuts")

        dirty, _, new = self.dirty_fixture("pending")
        _, output = self.invoke("read-cuts", dirty, new)
        self.assertIn(b"validator read cuts rejected with zero writes/flushes", output)

    def test_super_write_time_changes_are_legal_but_geometry_stays_fixed(self):
        image, old, new = self.dirty_fixture("pending", timestamp_change=True)
        self.invoke("reject", image, old)
        output, _ = self.invoke("accept", image, new)
        self.check_image(output, new)
        geometry, _, new = self.dirty_fixture("pending", geometry_change=True)
        self.invoke("reject-structural", geometry, new)

    def test_quiesced_shutdown_reclaims_runtime_held_orphans_and_failure_cuts(self):
        image, old, _, _, _ = self.clean_fixture(4096)
        output, message = self.invoke("shutdown-cuts", image, old)
        self.assertIn(b"four persistence models", message)
        self.check_image(output, old)
        for native in self.work.glob(output.name + ".*.native.img"):
            self.check_image(native, old)
            self.assertNotRegex(command("debugfs", "-R", "stat /victim", native).stdout, b"Inode:")
        crashes = list(self.work.glob(output.name + ".*.crash.img"))
        self.assertGreaterEqual(len(crashes), 12)
        for crash in crashes:
            result = subprocess.run(["e2fsck", "-fy", str(crash)], capture_output=True)
            self.assertIn(result.returncode, (0, 1), result.stdout + result.stderr)
            self.check_image(crash, old)
            self.assertNotRegex(command("debugfs", "-R", "stat /victim", crash).stdout, b"Inode:")

    def test_verified_esp_kernel_needs_no_root_duplicate_and_still_checks_uuid(self):
        original, kernel, _, _, _ = self.clean_fixture(4096)
        image = self.unique("esp-only-root.img")
        shutil.copyfile(original, image)
        command("debugfs", "-w", "-R", "rm /system/kernel.krl", image)
        # Legacy boot retains its original root-kernel requirement.
        self.invoke("missing-kernel", image, kernel)
        # A trusted loader verified its independent ESP kernel. Root UUID and
        # directory structure still pass through the real pre-replay validator.
        output, _ = self.invoke("esp-boot", image, kernel)
        command("e2fsck", "-fn", output)
        self.invoke("esp-reject", image, kernel, corruption="uuid")


if __name__ == "__main__":
    unittest.main()
