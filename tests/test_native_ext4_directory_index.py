# SPDX-License-Identifier: Apache-2.0
"""Linux checked htree fixtures, structural splits and transaction power cuts."""
import os
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest
from test_native_ext4_mapping import run, ROOT, CORE
from test_native_ext4_xattr import crc32c

HASH_UUID = "00112233-4455-6677-8899-aabbccddeeff"
HASH_WORDS = ("33221100", "77665544", "bbaa9988", "ffeeddcc")


class NativeExt4DirectoryIndexTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for program in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(program):
                raise unittest.SkipTest(program + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-indexed-")
        cls.work = Path(cls.temporary.name)
        cls.binary = cls.work / "indexed"
        sources = [CORE / (name + ".cpp") for name in
                   ("native", "journal", "write", "mapping", "orphan", "namespace", "attributes", "xattr",
                    "directory_index", "directory_hash")]
        flags = ["-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
                 "-fno-omit-frame-pointer"]
        run("clang++", *flags, *sources, ROOT / "tests/native_ext4_directory_index_harness.cpp", "-o", cls.binary)
        cls.feature_binary = cls.work / "feature-policy"
        run("clang++", *flags, *sources, ROOT / "tests/native_ext4_directory_feature_harness.cpp",
            "-o", cls.feature_binary)
        cls.hasher = cls.work / "hash"
        run("clang++", *flags, CORE / "directory_hash.cpp", ROOT / "tests/ext4_directory_hash_harness.cpp",
            "-o", cls.hasher)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:quarantine_size_mb=16",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def hashes(self, names, version=1):
        requests = "\n".join(" ".join([str(version), *HASH_WORDS, name.hex() or "-"]) for name in names) + "\n"
        result = run(self.hasher, input=requests.encode(), env=self.environment)
        output = [tuple(int(value, 16) for value in line.split()[1:]) for line in result.stdout.splitlines()]
        self.assertEqual(len(output), len(names))
        return output

    def seed_names(self, count, unsigned=False):
        candidates = [(("星际" if unsigned else "") + f"{number:06d}-" + "x" * (187 if unsigned else 193)).encode()
                      for number in range(count * 12)]
        selected = [name.decode() for name, value in zip(candidates, self.hashes(candidates, 4 if unsigned else 1))
                    if value[0] < 0x40000000]
        self.assertGreaterEqual(len(selected), count)
        return selected[:count]

    def mkfs(self, image, root, block, unsigned=False, checksum=True):
        with image.open("wb") as output:
            output.truncate(32 * 1024 * 1024)
        run("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", 256,
            "-O", "^orphan_file" + ("" if checksum else ",^metadata_csum"),
            "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", root, image)
        run("debugfs", "-w", "-R", f"set_super_value hash_seed {HASH_UUID}", image)
        run("debugfs", "-w", "-R", f"set_super_value flags {2 if unsigned else 1}", image)

    def number(self, image, name):
        return int(re.search(rb"Inode:\s+(\d+)", run("debugfs", "-R", f"stat {name}", image).stdout)[1])

    def inode_offset(self, data, number):
        block = 1024 << struct.unpack_from("<I", data, 1024 + 24)[0]
        per_group = struct.unpack_from("<I", data, 1024 + 40)[0]
        descriptor_size = struct.unpack_from("<H", data, 1024 + 254)[0]
        descriptor = (2 if block == 1024 else 1) * block + ((number - 1) // per_group) * descriptor_size
        table = struct.unpack_from("<I", data, descriptor + 8)[0]
        size = struct.unpack_from("<H", data, 1024 + 88)[0]
        return table * block + ((number - 1) % per_group) * size

    def inode_seed(self, data, number):
        seed = crc32c(0xFFFFFFFF, data[1024 + 0x68:1024 + 0x78])
        offset = self.inode_offset(data, number)
        return crc32c(crc32c(seed, struct.pack("<I", number)), data[offset + 0x64:offset + 0x68])

    def node(self, block, number, seed, entries, root=False, depth=0, version=1, checksum=True):
        data = bytearray(block)
        if root:
            struct.pack_into("<IHBB", data, 0, number, 12, 1, 2)
            data[8] = ord('.')
            struct.pack_into("<IHBB", data, 12, 2, block - 12, 2, 2)
            data[20:22] = b".."
            data[28:32] = bytes((version, 8, depth, 0))
        else:
            struct.pack_into("<H", data, 4, block)
        offset = 32 if root else 8
        limit = (block - offset - (8 if checksum else 0)) // 8
        self.assertLessEqual(len(entries), limit)
        struct.pack_into("<HH", data, offset, limit, len(entries))
        for index, (boundary, logical) in enumerate(entries):
            if index:
                struct.pack_into("<I", data, offset + index * 8, boundary)
            struct.pack_into("<I", data, offset + index * 8 + 4, logical)
        if checksum:
            tail = offset + limit * 8
            value = crc32c(crc32c(seed, data[:offset + len(entries) * 8]), data[tail:tail + 8])
            struct.pack_into("<I", data, tail + 4, value)
        return data

    def leaf(self, block, seed, entries, checksum=True):
        data = bytearray(block)
        limit = block - (12 if checksum else 0)
        offset = 0
        for index, (name, number) in enumerate(entries):
            encoded = name.encode()
            record = (8 + len(encoded) + 3) & ~3
            if index + 1 == len(entries):
                record = limit - offset
            struct.pack_into("<IHBB", data, offset, number, record, len(encoded), 1)
            data[offset + 8:offset + 8 + len(encoded)] = encoded
            offset += record
        if not entries:
            struct.pack_into("<H", data, 4, limit)
        if checksum:
            struct.pack_into("<IHBBI", data, limit, 0, 12, 0, 0xDE, crc32c(seed, data[:limit]))
        return data

    def synthetic(self, block, shape, unsigned=False, checksum=True):
        image = self.work / f"synthetic-{block}-{shape}{'-unsigned' if unsigned else ''}{'' if checksum else '-nocs'}.img"
        manifest = Path(str(image) + ".names")
        if image.exists():
            return image, manifest
        record = 208
        count = (block - (12 if checksum else 0)) // record
        names = self.seed_names(count + 1, unsigned)
        if shape == "collision":
            self.assertEqual(block, 1024)
            collision = json.loads((ROOT / "tests/fixtures/ext4_directory_hash_collision.json").read_text())
            first, second = (entry["name"] for entry in collision["entries"])
            boundary = int(collision["entries"][0]["major"], 16)
            candidates = self.seed_names(128)
            paired = list(zip(candidates, self.hashes([name.encode() for name in candidates])))
            lower = next(name for name, value in paired if value[0] < boundary)
            higher = [name for name, value in paired if value[0] > boundary][:2]
            self.assertEqual(len(higher), 2)
            names = [lower, first, *higher, second]
        root = self.work / ("root-" + image.stem)
        (root / "indexed").mkdir(parents=True)
        for name in names[:-1]:
            (root / "indexed" / name).write_bytes(b"indexed seed bytes")
        self.mkfs(image, root, block, unsigned, checksum)
        number = self.number(image, "/indexed")
        numbers = [(name, self.number(image, "/indexed/" + name)) for name in names[:-1]]
        root_cap, inner_cap = (block - 32 - (8 if checksum else 0)) // 8, (block - 8 - (8 if checksum else 0)) // 8
        total = 2 if shape in ("leaf", "collision") else root_cap + 1 if shape == "root" else root_cap * 2 + inner_cap
        script = self.work / "expand.commands"
        script.write_text("expand_dir /indexed\n" * (total - 1) +
                          "\n".join(f"bmap /indexed {logical}" for logical in range(total)) + "\n")
        mapped = run("debugfs", "-w", "-f", script, image).stdout
        physical = [int(line) for line in mapped.splitlines() if line.isdigit()]
        self.assertEqual(len(physical), total)
        run("debugfs", "-w", "-R", "set_inode_field /indexed flags 0x81000", image)
        data = bytearray(image.read_bytes())
        seed = self.inode_seed(data, number)
        pages = [self.leaf(block, seed, [], checksum) for _ in range(total)]
        if shape in ("leaf", "collision"):
            pages[0] = self.node(block, number, seed, [(0, 1)], root=True, checksum=checksum)
            pages[1] = self.leaf(block, seed, numbers, checksum)
        else:
            root_bounds = [0] + [((0x80000000 + (index - 1) * (0x80000000 // (root_cap - 1))) & ~1)
                                 for index in range(1, root_cap)]
            if shape == "root":
                pages[0] = self.node(block, number, seed,
                                     [(root_bounds[index], index + 1) for index in range(root_cap)], root=True,
                                     checksum=checksum)
                pages[1] = self.leaf(block, seed, numbers, checksum)
            else:
                pages[0] = self.node(block, number, seed,
                                     [(root_bounds[index], index + 1) for index in range(root_cap)], root=True, depth=1,
                                     checksum=checksum)
                first_leaf = root_cap + 1
                inner_bounds = [0] + [((0x40000000 + (index - 1) * (0x40000000 // (inner_cap - 1))) & ~1)
                                      for index in range(1, inner_cap)]
                pages[1] = self.node(block, number, seed,
                                     [(inner_bounds[index], first_leaf + index) for index in range(inner_cap)],
                                     checksum=checksum)
                pages[first_leaf] = self.leaf(block, seed, numbers, checksum)
                for index in range(1, root_cap):
                    logical = first_leaf + inner_cap + index - 1
                    pages[index + 1] = self.node(block, number, seed, [(root_bounds[index], logical)], checksum=checksum)
        for logical, page in enumerate(pages):
            data[physical[logical] * block:(physical[logical] + 1) * block] = page
        image.write_bytes(data)
        manifest.write_text("\n".join(names) + "\n")
        result = subprocess.run(["e2fsck", "-fn", str(image)], capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return image, manifest

    def linux_fixture(self, block, checksum=True):
        image = self.work / f"linux-{block}{'' if checksum else '-nocs'}.img"
        manifest = Path(str(image) + ".names")
        if image.exists():
            return image, manifest
        root = self.work / ("root-" + image.stem)
        (root / "indexed").mkdir(parents=True)
        (root / "second").mkdir()
        for number in range(500):
            (root / "indexed" / f"f{number:04d}").write_bytes(b"indexed seed bytes")
        self.mkfs(image, root, block, checksum=checksum)
        optimized = subprocess.run(["e2fsck", "-fyD", str(image)], capture_output=True)
        self.assertIn(optimized.returncode, (0, 1), optimized.stdout + optimized.stderr)
        manifest.write_text("f0000\nunused-new-name\n")
        self.assertIn(b"Flags: 0x81000", run("debugfs", "-R", "stat /indexed", image).stdout)
        return image, manifest

    def reseal_node(self, data, number, physical, root=True):
        block = 1024 << struct.unpack_from("<I", data, 1024 + 24)[0]
        offset = 32 if root else 8
        start = physical * block
        limit, count = struct.unpack_from("<HH", data, start + offset)
        tail = start + offset + limit * 8
        struct.pack_into("<I", data, tail + 4, 0)
        checksum = crc32c(crc32c(self.inode_seed(data, number), data[start:start + offset + count * 8]),
                          data[tail:tail + 8])
        struct.pack_into("<I", data, tail + 4, checksum)

    def test_imported_linux_indexed_namespace_operations(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                image, manifest = self.linux_fixture(block)
                self.invoke("normal", image, manifest, 0, 0)

    def test_collision_continuation_crosses_split_and_peer_removal(self):
        image, manifest = self.synthetic(1024, "collision")
        self.invoke("collision", image, manifest, 0, 1)

    def test_unsigned_hash_flag_on_imported_high_byte_names(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                image, manifest = self.synthetic(block, "root", unsigned=True)
                self.invoke("split", image, manifest, 1, 2)

    def test_without_metadata_checksums_imported_and_capacity_boundary_splits(self):
        for block in (1024, 4096):
            with self.subTest(block=block, shape="Linux"):
                image, manifest = self.linux_fixture(block, checksum=False)
                self.invoke("normal", image, manifest, 0, 0)
            for shape, depth, appended in (("root", 1, 2), ("internal", 2, 3)):
                with self.subTest(block=block, shape=shape):
                    image, manifest = self.synthetic(block, shape, checksum=False)
                    self.invoke("split", image, manifest, depth, appended)

    def test_malformed_crc_roles_ranges_and_headers_reject_before_writes(self):
        image, manifest = self.synthetic(1024, "internal")
        number = self.number(image, "/indexed")
        physical = [int(run("debugfs", "-R", f"bmap /indexed {logical}", image).stdout.strip())
                    for logical in (0, 1, 124)]
        for case in ("root_crc", "leaf_crc", "duplicate", "range", "role", "count", "hash_version", "leaf_range",
                     "missing_dir_index", "hash_flags"):
            with self.subTest(case=case):
                data = bytearray(image.read_bytes())
                root, inner, leaf = (value * 1024 for value in physical)
                if case == "root_crc":
                    data[root + 1020] ^= 1
                elif case == "leaf_crc":
                    data[leaf + 1020] ^= 1
                elif case == "duplicate":
                    struct.pack_into("<I", data, root + 44, 1)
                    self.reseal_node(data, number, physical[0])
                elif case == "range":
                    struct.pack_into("<I", data, root + 36, 999999)
                    self.reseal_node(data, number, physical[0])
                elif case == "role":
                    struct.pack_into("<I", data, inner + 12, 1)
                    self.reseal_node(data, number, physical[1], root=False)
                elif case == "count":
                    struct.pack_into("<H", data, inner + 10, 0)
                    self.reseal_node(data, number, physical[1], root=False)
                elif case == "hash_version":
                    data[root + 28] = 4
                    self.reseal_node(data, number, physical[0])
                elif case == "leaf_range":
                    candidates = [(f"bad{index:06d}-" + "z" * 190).encode() for index in range(40)]
                    bad_name = next(name for name, value in zip(candidates, self.hashes(candidates))
                                    if value[0] >= 0x80000000)
                    self.assertEqual(len(bad_name), 200)
                    data[leaf + 8:leaf + 208] = bad_name
                    struct.pack_into("<I", data, leaf + 1020,
                                     crc32c(self.inode_seed(data, number), data[leaf:leaf + 1012]))
                else:
                    if case == "missing_dir_index":
                        compatible = struct.unpack_from("<I", data, 1024 + 0x5C)[0]
                        struct.pack_into("<I", data, 1024 + 0x5C, compatible & ~0x20)
                    else:
                        struct.pack_into("<I", data, 1024 + 0x160, 3)
                    struct.pack_into("<I", data, 1024 + 0x3FC, crc32c(0xFFFFFFFF, data[1024:1024 + 0x3FC]))
                broken = self.work / f"broken-{case}.img"
                broken.write_bytes(data)
                self.invoke("mountreject" if case == "hash_flags" else "reject", broken, manifest, 0, 0)

    def invoke(self, mode, image, manifest, depth, appended):
        output = self.work / (image.stem + "-" + mode + "-result.img")
        try:
            result = run(self.binary, mode, image, output, manifest, depth, appended,
                         env=self.environment, timeout=900)
        except AssertionError as error:
            detail = subprocess.run(["e2fsck", "-fn", str(output)], capture_output=True).stdout if output.exists() else b""
            raise AssertionError(str(error) + "\n" + detail.decode(errors="replace")) from error
        return output, result

    def test_synthetic_leaf_root_and_internal_full_splits_are_linux_valid(self):
        for block in (1024, 2048, 4096):
            for shape, depth, appended in (("leaf", 0, 1), ("root", 1, 2), ("internal", 2, 3)):
                with self.subTest(block=block, shape=shape):
                    image, manifest = self.synthetic(block, shape)
                    self.invoke("split", image, manifest, depth, appended)

    def test_every_structural_split_write_flush_cut(self):
        for block in (1024, 2048, 4096):
            for shape, depth, appended in (("leaf", 0, 1), ("root", 1, 2), ("internal", 2, 3)):
                with self.subTest(block=block, shape=shape):
                    image, manifest = self.synthetic(block, shape)
                    _, result = self.invoke("cuts", image, manifest, depth, appended)
                    print(f"block={block} shape={shape}: " + result.stdout.decode().strip(), flush=True)
        image, manifest = self.synthetic(1024, "collision")
        _, result = self.invoke("cuts", image, manifest, 0, 1)
        print("collision: " + result.stdout.decode().strip(), flush=True)

    def test_linux_direct_replay_of_depth_two_and_large_dir_feature_upgrade(self):
        image, manifest = self.synthetic(1024, "internal")
        pending, _ = self.invoke("pending", image, manifest, 2, 3)
        recovered = subprocess.run(["e2fsck", "-fy", str(pending)], capture_output=True)
        self.assertIn(recovered.returncode, (0, 1), recovered.stdout + recovered.stderr)
        run("e2fsck", "-fn", pending)
        incompatible = struct.unpack_from("<I", pending.read_bytes(), 1024 + 0x60)[0]
        self.assertTrue(incompatible & 0x4000)
        name = manifest.read_text().splitlines()[-1]
        self.assertRegex(run("debugfs", "-R", "stat /indexed/" + name, pending).stdout, rb"Inode:\s+\d+")

    def test_torn_feature_bit_and_inode_mapping_checkpoints(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                image, manifest = self.synthetic(block, "internal")
                self.invoke("torn", image, manifest, 2, 3)

    def test_uncontrolled_large_dir_feature_afterstates_and_missing_depth_two_flag(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                image, manifest = self.synthetic(block, "leaf")
                run(self.feature_binary, image, env=self.environment)
        image, manifest = self.synthetic(1024, "internal")
        output, _ = self.invoke("split", image, manifest, 2, 3)
        data = bytearray(output.read_bytes())
        incompatible = struct.unpack_from("<I", data, 1024 + 0x60)[0]
        self.assertTrue(incompatible & 0x4000)
        struct.pack_into("<I", data, 1024 + 0x60, incompatible & ~0x4000)
        struct.pack_into("<I", data, 1024 + 0x3FC, crc32c(0xFFFFFFFF, data[1024:1024 + 0x3FC]))
        broken = self.work / "depth-two-without-large-dir.img"
        broken.write_bytes(data)
        self.invoke("reject", broken, manifest, 2, 3)


if __name__ == "__main__":
    unittest.main()
