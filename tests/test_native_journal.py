# SPDX-License-Identifier: Apache-2.0
"""Check bounded original JBD2 transactions and Linux recovery interoperability."""
import os
import hashlib
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"


def command(*arguments, **options):
    result = subprocess.run([str(arg) for arg in arguments], capture_output=True, **options)
    if result.returncode:
        raise AssertionError(f"{arguments}: exit {result.returncode}\n{result.stdout.decode(errors='replace')}\n"
                             f"{result.stderr.decode(errors='replace')}")
    return result


def crc32c(data, seed=0xffffffff):
    for value in data:
        seed ^= value
        for _ in range(8):
            seed = (seed >> 1) ^ (0x82f63b78 if seed & 1 else 0)
    return seed


class NativeJournalTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(tool):
                raise unittest.SkipTest(f"{tool} is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-native-journal-")
        cls.work = Path(cls.temporary.name)
        cls.harness = cls.work / "journal"
        command("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", CORE / "journal.cpp",
                ROOT / "tests/native_journal_harness.cpp", "-o", cls.harness)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1")

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def test_crash_prefixes_errors_and_rejections(self):
        result = command(self.harness, "selftest", env=self.environment)
        self.assertIn(b"journal atomic crash prefixes", result.stdout)

    def test_deferred_clear_preserves_acknowledged_data_and_sync_failure_latches(self):
        result = command(self.harness, "deferredtest", env=self.environment, timeout=120)
        self.assertIn(b"deferred clear: five commit barriers", result.stdout)
        self.assertIn(b"four on equal-length reuse", result.stdout)
        self.assertIn(b"sync failures, corruption", result.stdout)

    def test_alternating_log_power_loss_reordering_and_errors(self):
        result = command(self.harness, "alternatingtest", env=self.environment, timeout=120)
        self.assertIn(b"crash/reorder snapshots", result.stdout)
        print(result.stdout.decode().strip())

    def test_linux_and_native_replay_alternating_publication_subsets(self):
        for version in (0, 2, 3):
            with self.subTest(checksum=version):
                image, options, size = self.make_fixture(version=version, size_mib=32)
                mapping = list(map(int, options[-1].read_text().split()))
                with image.open("r+b") as stream:
                    # A stale compatibility descriptor and bogus successor
                    # records at each stop must be erased before publication.
                    for logical in (1, 6, 121):
                        stream.seek(mapping[logical] * size)
                        stream.write(bytes([0xbd]) * size)
                command(self.harness, "pending-alternating", *options, env=self.environment)
                with image.open("rb") as stream:
                    def record(logical):
                        stream.seek(mapping[logical] * size)
                        return stream.read(size)

                    anchor = record(0)
                    tid, start = struct.unpack_from(">II", anchor, 24)
                    self.assertEqual(start, 117)
                    for logical in (1, 6, 121):
                        self.assertEqual(record(logical), bytes(size))
                    self.assertEqual(struct.unpack_from(">III", record(2)),
                                     (0xc03b3998, 1, (tid - 1) & 0xffffffff))
                    self.assertEqual(struct.unpack_from(">III", record(start)), (0xc03b3998, 1, tid))
                    self.assertEqual(struct.unpack_from(">III", record(start + 3)), (0xc03b3998, 2, tid))
                old = struct.pack(">I", 0xc03b3998) + bytes([0x55]) * (size - 4) + bytes([0x66]) * size
                self.assertEqual(command("debugfs", "-R", "cat /target", image).stdout, old)
                # Both one-sector publication records can persist in either
                # order. Only the combination authorizes the new checkpoint.
                for publish, commit in ((True, True), (True, False), (False, True), (False, False)):
                    with self.subTest(anchor=publish, commit=commit):
                        native = image.with_name("native.img")
                        linux = image.with_name("linux.img")
                        shutil.copyfile(image, native)
                        with native.open("r+b") as stream:
                            if not publish:
                                previous = bytearray(anchor)
                                struct.pack_into(">II", previous, 24, (tid - 1) & 0xffffffff, 2)
                                if version:
                                    struct.pack_into(">I", previous, 0xfc, 0)
                                    struct.pack_into(">I", previous, 0xfc, crc32c(previous[:1024]))
                                stream.seek(mapping[0] * size)
                                stream.write(previous)
                            if not commit:
                                stream.seek(mapping[start + 3] * size)
                                stream.write(bytes(size))
                        shutil.copyfile(native, linux)
                        action = "discard" if publish and not commit else "recover"
                        command(self.harness, action, native, *options[1:], env=self.environment)
                        command("e2fsck", "-fn", native)
                        self.linux_finish(linux)
                        for recovered in (native, linux):
                            if publish and commit:
                                self.assert_payload(recovered, size)
                            else:
                                self.assertEqual(command("debugfs", "-R", "cat /target", recovered).stdout, old)
                shutil.rmtree(image.parent)

    def test_linux_and_native_discard_equal_length_tail_after_sequence_wrap(self):
        for version in (0, 2, 3):
            with self.subTest(checksum=version):
                image, options, size = self.make_fixture(version=version, size_mib=32)
                mapping = list(map(int, options[-1].read_text().split()))
                with image.open("r+b") as stream:
                    stream.seek(mapping[0] * size)
                    header = bytearray(stream.read(1024))
                    struct.pack_into(">I", header, 24, 0xffffffff)
                    if version:
                        struct.pack_into(">I", header, 0xfc, 0)
                        struct.pack_into(">I", header, 0xfc, crc32c(header))
                    stream.seek(mapping[0] * size)
                    stream.write(header)
                command(self.harness, "equal-tail", *options, env=self.environment)
                # Prove the new log images are durable and the old commit is
                # still present. A zeroed slot would test the ordinary path.
                with image.open("rb") as stream:
                    def record(index):
                        stream.seek(mapping[index] * size)
                        return stream.read(size)

                    self.assertEqual(struct.unpack_from(">II", record(0), 24), (0, 1))
                    self.assertEqual(struct.unpack_from(">III", record(1)), (0xc03b3998, 1, 0))
                    self.assertEqual(record(2), bytes(4) + bytes([0x55]) * (size - 4))
                    self.assertEqual(record(3), bytes([0x99]) * size)
                    self.assertEqual(struct.unpack_from(">III", record(4)), (0xc03b3998, 2, 0xffffffff))
                native = image.with_name("native.img")
                shutil.copyfile(image, native)
                command(self.harness, "discard", native, *options[1:], env=self.environment)
                self.assert_payload(native, size)
                command("e2fsck", "-fn", native)
                self.linux_finish(image)
                self.assert_payload(image, size)
                shutil.rmtree(image.parent)

    def test_linux_and_native_discard_reused_extended_slot_after_shorter_commit(self):
        for count, mode in ((64, "reused-tail"), (112, "reused-growth")):
            with self.subTest(count=count):
                self.check_reused_slot(count, mode)

    def check_reused_slot(self, count, mode):
        image, options, block = self.make_fixture(version=3, size_mib=32, data_blocks=count, label=mode)
        mapping = list(map(int, options[-1].read_text().split()))
        targets = image.parent / "data-map.txt"
        targets.write_bytes(command("debugfs", "-R", "blocks /target", image).stdout)
        command(self.harness, mode, *options, targets, env=self.environment)
        with image.open("rb") as stream:
            def record(index):
                stream.seek(mapping[index] * block)
                return stream.read(block)

            sequence, first = struct.unpack_from(">II", record(0), 24)
            self.assertEqual(struct.unpack_from(">III", record(first)), (0xc03b3998, 1, sequence))
            self.assertEqual(record(first + count), bytes([0xa5]) * block)
            age = 5 if mode == "reused-growth" else 2
            self.assertEqual(struct.unpack_from(">III", record(first + count + 1)),
                             (0xc03b3998, 2, (sequence - age) & 0xffffffff))
        native = image.with_name("native.img")
        shutil.copyfile(image, native)
        command(self.harness, "discard", native, *options[1:], env=self.environment)
        command("e2fsck", "-fn", native)
        self.linux_finish(image)
        expected = b"".join(bytes([0x40 + i]) * block for i in range(count))
        for recovered in (native, image):
            self.assertEqual(command("debugfs", "-R", "cat /target", recovered).stdout,
                             struct.pack(">I", 0xc03b3998) + expected[4:])

    def test_linux_and_native_replay_retained_checkpointed_transactions(self):
        for block in (1024, 2048, 4096):
            for version in (0, 2, 3):
                with self.subTest(block=block, checksum=version):
                    image, options, size = self.make_fixture(block, version)
                    command(self.harness, "commit-retained", *options, env=self.environment)
                    native = image.with_name("native.img")
                    shutil.copyfile(image, native)
                    command(self.harness, "recover", native, *options[1:], env=self.environment)
                    command("e2fsck", "-fn", native)
                    self.assert_payload(native, size)
                    result = subprocess.run(["e2fsck", "-fy", str(image)], capture_output=True)
                    self.assertIn(result.returncode, (0, 1), result.stdout + result.stderr)
                    command("e2fsck", "-fn", image)
                    self.assert_payload(image, size)
                    # Keep the nine fixtures sequential on small host tmpfs.
                    shutil.rmtree(image.parent)

    def test_large_writes_use_the_usable_ring_after_the_first_log_block(self):
        image, options, block = self.make_fixture(size_mib=32, data_blocks=64)
        # The journal inode size is constant. Only the usable ring changes.
        for available, expected in ((65, 16), (66, 16), (114, 64), (115, 112), (67, 64)):
            with self.subTest(available=available):
                with image.open("r+b") as stream:
                    stream.seek(options[2] * block + 0x14)
                    stream.write(struct.pack(">I", options[3] - available))
                result = command(self.harness, "write-capacity", *options, env=self.environment)
                self.assertEqual(int(result.stdout), min(64, expected))
                result = command(self.harness, "growth-capacity", *options, env=self.environment)
                self.assertEqual(int(result.stdout), expected)
        # Crash after the last possible commit but before checkpointing.
        # A session with the default limit must still find the end of the log.
        targets = image.parent / "data-map.txt"
        targets.write_bytes(command("debugfs", "-R", "blocks /target", image).stdout)
        command(self.harness, "pending-extended", *options, targets, env=self.environment)
        command(self.harness, "recover", *options, env=self.environment)
        payload = command("debugfs", "-R", "cat /target", image).stdout
        expected = b"".join(bytes([0x40 + i]) * block for i in range(64))
        self.assertEqual(payload, struct.pack(">I", 0xc03b3998) + expected[4:])

    def test_extended_commits_recover_in_linux_and_ordinary_native_sessions(self):
        for count, mode in ((17, "commit-extended"), (33, "pending-extended"), (64, "pending-extended"),
                            (65, "pending-growth"), (112, "pending-growth")):
            with self.subTest(count=count):
                image, options, block = self.make_fixture(version=3, data_blocks=count, label=str(count))
                physical = [int(value) for value in command("debugfs", "-R", "blocks /target", image).stdout.split()]
                targets = image.parent / "data-map.txt"
                targets.write_text("".join(f"{value}\n" for value in physical))
                command(self.harness, mode, *options, targets, env=self.environment)
                if mode.startswith("pending"):
                    native = image.with_name("native.img")
                    shutil.copyfile(image, native)
                    command(self.harness, "recover", native, *options[1:], env=self.environment)
                    command("e2fsck", "-fn", native)
                    native_data = command("debugfs", "-R", "cat /target", native).stdout
                command("e2fsck", "-fy", image)
                actual = command("debugfs", "-R", "cat /target", image).stdout
                expected = b"".join(bytes([0x40 + i]) * block for i in range(count))
                expected = struct.pack(">I", 0xc03b3998) + expected[4:]
                self.assertEqual(actual, expected)
                if mode.startswith("pending"):
                    self.assertEqual(native_data, expected)

    def test_clean_cache_and_batched_io_preserve_crash_semantics(self):
        result = command(self.harness, "batchtest", env=self.environment, timeout=120)
        self.assertIn(b"clean cache:", result.stdout)
        self.assertIn(b"commit writes: 37 -> 7; flushes: 6", result.stdout)
        self.assertIn(b"crash/subset states, fragmentation, checksums and wrap passed", result.stdout)
        print(result.stdout.decode().strip())

    def make_fixture(self, block_size=4096, version=0, data_blocks=2, wide=True, size_mib=128, journal_mib=0, label=""):
        name = self.id().split(".")[-1] + f"-{block_size}-v{version}-n{data_blocks}-w{wide}-s{size_mib}-{label}"
        work = self.work / name
        work.mkdir()
        files = work / "files"
        files.mkdir()
        (files / "target").write_bytes((bytes([0x11]) * block_size + bytes([0x22]) * block_size) if data_blocks == 2 else bytes([0x11]) * (block_size * data_blocks))
        image = work / "disk.img"
        with image.open("wb") as stream:
            stream.truncate(size_mib * 1024 * 1024)
        journal_options = ["-J", f"size={journal_mib}"] if journal_mib else []
        command("mke2fs", "-q", "-F", "-t", "ext4", "-b", block_size, "-O",
                "^orphan_file" + (",^64bit" if not wide else ""),
                "-E", "lazy_itable_init=0,lazy_journal_init=0", *journal_options, "-d", files, image)
        if version:
            script = work / "enable-checksum.txt"
            script.write_text(f"journal_open -c -v {version}\njournal_close\n")
            command("debugfs", "-w", "-f", script, image)
        journal = [int(value) for value in command("debugfs", "-R", "blocks <8>", image).stdout.split()]
        data = [int(value) for value in command("debugfs", "-R", "blocks /target", image).stdout.split()]
        self.assertTrue(journal)
        self.assertEqual(len(data), data_blocks)
        with image.open("r+b") as stream:
            stream.seek(journal[0] * block_size + 16)
            journal_blocks, = struct.unpack(">I", stream.read(4))
            self.assertLessEqual(journal_blocks, 32768)
            stream.seek(1024)
            superblock = bytearray(stream.read(1024))
            incompatible, = struct.unpack_from("<I", superblock, 0x60)
            struct.pack_into("<I", superblock, 0x60, incompatible | 4)
            readonly, = struct.unpack_from("<I", superblock, 0x64)
            if readonly & 0x400:
                struct.pack_into("<I", superblock, 1020, crc32c(superblock[:1020]))
            stream.seek(1024)
            stream.write(superblock)
        low, = struct.unpack_from("<I", superblock, 4)
        high, = struct.unpack_from("<I", superblock, 0x150)
        blocks = low | (high << 32 if incompatible & 0x80 else 0)
        queries = work / "journal-queries.txt"
        queries.write_text("".join(f"bmap <8> {index}\n" for index in range(journal_blocks)))
        output = command("debugfs", "-f", queries, image).stdout.decode()
        mapping = [int(line.strip()) for line in output.splitlines() if line.strip().isdigit()]
        self.assertEqual(len(mapping), journal_blocks)
        mapping_file = work / "journal-map.txt"
        mapping_file.write_text("".join(f"{value}\n" for value in mapping))
        options = (image, block_size, journal[0], journal_blocks, blocks,
                   superblock[0x68:0x78].hex(), *data[:2], mapping_file)
        return image, options, block_size

    def assert_payload(self, image, block_size):
        result = command("debugfs", "-R", "cat /target", image)
        expected = b"\xc0\x3b\x39\x98" + bytes([0x77]) * (block_size - 4) + bytes([0x88]) * block_size
        self.assertEqual(result.stdout, expected)

    def test_linux_replays_committed_uncheckpointed_transaction(self):
        for block_size in (1024, 2048, 4096):
            with self.subTest(block_size=block_size):
                image, options, size = self.make_fixture(block_size)
                command(self.harness, "pending", *options, env=self.environment)
                result = subprocess.run(["e2fsck", "-fy", str(image)], capture_output=True)
                self.assertIn(result.returncode, (0, 1), result.stdout + result.stderr)
                self.assert_payload(image, size)
                command("e2fsck", "-fn", image)

    def test_native_replays_its_committed_transaction(self):
        image, options, size = self.make_fixture()
        command(self.harness, "pending", *options, env=self.environment)
        command(self.harness, "recover", *options, env=self.environment)
        result = subprocess.run(["e2fsck", "-fy", str(image)], capture_output=True)
        self.assertIn(result.returncode, (0, 1), result.stdout + result.stderr)
        self.assert_payload(image, size)
        command("e2fsck", "-fn", image)

    def test_normal_commit_checkpoints_to_linux_clean_contents(self):
        image, options, size = self.make_fixture()
        command(self.harness, "commit", *options, env=self.environment)
        result = subprocess.run(["e2fsck", "-fy", str(image)], capture_output=True)
        self.assertIn(result.returncode, (0, 1), result.stdout + result.stderr)
        self.assert_payload(image, size)


    def linux_write(self, image, options, transactions, version):
        work = image.parent
        script = work / "linux-write.txt"
        lines = [f"journal_open -c -v {version}" if version else "journal_open"]
        for index, (blocks, data, revokes, uncommitted) in enumerate(transactions):
            payload = work / f"payload-{index}.bin"
            payload.write_bytes(data)
            arguments = ""
            if blocks:
                arguments += " -b " + ",".join(map(str, blocks))
            if revokes:
                arguments += " -r " + ",".join(map(str, revokes))
            if uncommitted:
                arguments += " -c"
            lines.append(f"journal_write{arguments} {payload}")
        lines.append("journal_close")
        script.write_text("\n".join(lines) + "\n")
        command("debugfs", "-w", "-f", script, image)

    def linux_finish(self, image):
        result = subprocess.run(["e2fsck", "-fy", str(image)], capture_output=True)
        self.assertIn(result.returncode, (0, 1), result.stdout + result.stderr)
        command("e2fsck", "-fn", image)

    def file_digest(self, image):
        digest = hashlib.sha256()
        with image.open("rb") as source:
            while chunk := source.read(1024 * 1024):
                digest.update(chunk)
        return digest.digest()

    def test_checksums_v2_v3_writer_and_linux_replay_on_all_block_sizes(self):
        for version in (2, 3):
            for size in (1024, 2048, 4096):
                with self.subTest(version=version, size=size):
                    image, options, block_size = self.make_fixture(size, version)
                    command(self.harness, "pending", *options, env=self.environment)
                    native = image.parent / "native.img"
                    command("cp", "--sparse=always", image, native)
                    native_options = (native, *options[1:])
                    command(self.harness, "recover", *native_options, env=self.environment)
                    self.linux_finish(native)
                    self.assert_payload(native, block_size)
                    self.linux_finish(image)
                    self.assert_payload(image, block_size)

    def test_linux_multiple_transactions_revokes_and_readded_blocks(self):
        for version in (0, 2, 3):
            for add_again in (False, True):
                with self.subTest(version=version, add_again=add_again):
                    image, options, size = self.make_fixture(version=version, wide=add_again)
                    first, second = options[6:8]
                    payload = b"\xc0\x3b\x39\x98" + bytes([0x77]) * (size - 4) + bytes([0x88]) * size
                    transactions = [([first, second], payload, [], False), ([], b"", [first], False)]
                    if add_again:
                        transactions.append(([first], bytes([0x99]) * size, [], False))
                    self.linux_write(image, options, transactions, version)
                    linux = image.parent / "linux-replayed.img"
                    command("cp", "--sparse=always", image, linux)
                    self.linux_finish(linux)
                    command(self.harness, "recover", *options, env=self.environment)
                    self.linux_finish(image)
                    expected = bytes([0x99 if add_again else 0x11]) * size + bytes([0x88]) * size
                    self.assertEqual(command("debugfs", "-R", "cat /target", image).stdout, expected)
                    self.assertEqual(command("debugfs", "-R", "cat /target", linux).stdout, expected)

    def test_linux_multi_descriptor_transaction_and_large_lazy_policy(self):
        for version in (0, 2, 3):
            with self.subTest(version=version):
                image, options, size = self.make_fixture(version=version, data_blocks=512)
                blocks = list(map(int, command("debugfs", "-R", "blocks /target", image).stdout.split()))
                payload = bytes([0xa7]) * (512 * size)
                self.linux_write(image, options, [(blocks, payload, [], False)], version)
                before = self.file_digest(image)
                command(self.harness, "reject-large-policy", *options, env=self.environment)
                self.assertEqual(self.file_digest(image), before)
                linux = image.parent / "linux.img"
                command("cp", "--sparse=always", image, linux)
                self.linux_finish(linux)
                command(self.harness, "recover-large", *options, env=self.environment)
                self.linux_finish(image)
                self.assertEqual(command("debugfs", "-R", "cat /target", image).stdout, payload)
                self.assertEqual(command("debugfs", "-R", "cat /target", linux).stdout, payload)

    def test_default_system_scale_32768_block_journal(self):
        image, options, size = self.make_fixture(version=3, size_mib=3072, journal_mib=128)
        self.assertEqual(options[3], 32768)
        command(self.harness, "pending", *options, env=self.environment)
        command(self.harness, "recover", *options, env=self.environment)
        self.linux_finish(image)
        self.assert_payload(image, size)

    def test_checksum_corruption_is_rejected_before_any_writes(self):
        for kind in ("super", "descriptor", "tag", "data", "revoke", "commit-before-newer"):
            with self.subTest(kind=kind):
                image, options, size = self.make_fixture(version=3, wide=kind != "super", label=kind)
                first, second = options[6:8]
                payload = bytes([0x77]) * size + bytes([0x88]) * size
                transactions = [([first, second], payload, [], False)]
                if kind in ("revoke", "commit-before-newer"):
                    transactions.append(([], b"", [first], False))
                self.linux_write(image, options, transactions, 3)
                mapping = list(map(int, options[-1].read_text().split()))
                logical, offset = {"super": (0, 0x90), "descriptor": (1, 90), "tag": (1, 24),
                                   "data": (2, 80), "revoke": (5, 50), "commit-before-newer": (4, 16)}[kind]
                with image.open("r+b") as stream:
                    stream.seek(mapping[logical] * size)
                    block = bytearray(stream.read(size))
                    block[offset] ^= 1
                    if kind == "tag":
                        block[-4:] = bytes(4)
                        checksum_seed = crc32c(bytes.fromhex(options[5]))
                        struct.pack_into(">I", block, size - 4, crc32c(block, checksum_seed))
                    stream.seek(mapping[logical] * size)
                    stream.write(block)
                before = self.file_digest(image)
                command(self.harness, "reject-open" if kind == "super" else "reject", *options,
                        env=self.environment)
                self.assertEqual(self.file_digest(image), before)

    def test_torn_or_missing_commit_discards_only_uncommitted_tail(self):
        for version in (2, 3):
            for tail in ("missing", "torn"):
                with self.subTest(version=version, tail=tail):
                    image, options, size = self.make_fixture(version=version, label=tail)
                    first, second = options[6:8]
                    payload = bytes([0x77]) * size + bytes([0x88]) * size
                    self.linux_write(image, options, [([first, second], payload, [], tail == "missing")], version)
                    if tail == "torn":
                        mapping = list(map(int, options[-1].read_text().split()))
                        with image.open("r+b") as stream:
                            stream.seek(mapping[4] * size + 16)
                            byte = stream.read(1)
                            stream.seek(-1, 1)
                            stream.write(bytes([byte[0] ^ 1]))
                    command(self.harness, "discard", *options, env=self.environment)
                    self.linux_finish(image)
                    self.assertEqual(command("debugfs", "-R", "cat /target", image).stdout,
                                     bytes([0x11]) * size + bytes([0x22]) * size)

    def test_committed_prefix_excludes_uncommitted_images_and_revokes(self):
        for version in (0, 2, 3):
            for revoked in (False, True):
                with self.subTest(version=version, revoked=revoked):
                    image, options, size = self.make_fixture(version=version, label=str(revoked))
                    first, second = options[6:8]
                    payload = bytes([0x77]) * size + bytes([0x88]) * size
                    tail = ([], b"", [first], True) if revoked else ([first], bytes([0x99]) * size, [], True)
                    self.linux_write(image, options, [([first, second], payload, [], False), tail], version)
                    linux = image.parent / "linux.img"
                    command("cp", "--sparse=always", image, linux)
                    self.linux_finish(linux)
                    command(self.harness, "recover", *options, env=self.environment)
                    self.linux_finish(image)
                    self.assertEqual(command("debugfs", "-R", "cat /target", image).stdout, payload)
                    self.assertEqual(command("debugfs", "-R", "cat /target", linux).stdout, payload)

    def test_sequence_wrap_revoke_and_latest_image(self):
        for version in (0, 2, 3):
            with self.subTest(version=version):
                image, options, size = self.make_fixture(version=version)
                first, second = options[6:8]
                self.linux_write(image, options,
                                 [([first, second], bytes([0x77]) * size + bytes([0x88]) * size, [], False),
                                  ([], b"", [first], False), ([first], bytes([0x99]) * size, [], False)], version)
                mapping = list(map(int, options[-1].read_text().split()))
                seed = crc32c(bytes.fromhex(options[5]))
                with image.open("r+b") as stream:
                    def read(logical):
                        stream.seek(mapping[logical] * size)
                        return bytearray(stream.read(size))

                    def write(logical, block):
                        stream.seek(mapping[logical] * size)
                        stream.write(block)

                    def seal(block, offset, checksum_seed=seed):
                        struct.pack_into(">I", block, offset, 0)
                        struct.pack_into(">I", block, offset, crc32c(block, checksum_seed))

                    for logical, sequence in ((1, 0xfffffffe), (4, 0xfffffffe), (5, 0xffffffff),
                                              (6, 0xffffffff), (7, 0), (9, 0)):
                        block = read(logical)
                        struct.pack_into(">I", block, 8, sequence)
                        kind, = struct.unpack_from(">I", block, 4)
                        if version and kind == 1:
                            base = 16 if version == 3 else 14
                            positions = ((12, logical + 1), (12 + base + 16, logical + 2)) if logical == 1 else ((12, 8),)
                            for position, data_logical in positions:
                                checksum = crc32c(struct.pack(">I", sequence) + read(data_logical), seed)
                                struct.pack_into(">I" if version == 3 else ">H", block,
                                                 position + (12 if version == 3 else 4),
                                                 checksum if version == 3 else checksum & 0xffff)
                        if version:
                            seal(block, 16 if kind == 2 else size - 4)
                        write(logical, block)
                    superblock = read(0)
                    struct.pack_into(">I", superblock, 24, 0xfffffffe)
                    if version:
                        header = superblock[:1024]
                        seal(header, 0xfc, 0xffffffff)
                        superblock[:1024] = header
                    write(0, superblock)
                linux = image.parent / "linux.img"
                command("cp", "--sparse=always", image, linux)
                self.linux_finish(linux)
                command(self.harness, "recover", *options, env=self.environment)
                self.linux_finish(image)
                expected = bytes([0x99]) * size + bytes([0x88]) * size
                self.assertEqual(command("debugfs", "-R", "cat /target", image).stdout, expected)
                self.assertEqual(command("debugfs", "-R", "cat /target", linux).stdout, expected)



if __name__ == "__main__":
    unittest.main()
