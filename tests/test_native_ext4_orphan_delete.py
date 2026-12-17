# SPDX-License-Identifier: Apache-2.0
"""Large unlink/replacement, live zero-link inodes, and restartable orphan recovery."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest
from test_native_ext4_mapping import NativeExt4MappingFixture as _MappingFixture, run, ROOT, CORE


class NativeExt4OrphanDeleteTests(_MappingFixture):
    @classmethod
    def setUpClass(cls):
        for command in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(command):
                raise unittest.SkipTest(command + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-orphan-delete-")
        cls.work = Path(cls.temporary.name)
        cls.harness = cls.work / "orphan-delete"
        sources = [CORE / (name + ".cpp") for name in
                   ("native", "journal", "write", "mapping", "orphan", "namespace", "attributes", "xattr",
                    "directory_index", "directory_hash")]
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", *sources,
            ROOT / "tests/native_ext4_orphan_delete_harness.cpp", "-o", cls.harness)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:quarantine_size_mb=16",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.root = cls.work / "root"
        cls.root.mkdir()
        (cls.root / "target").touch()
        (cls.root / "linked").touch()
        (cls.root / "source").write_bytes(b"replacement source bytes")
        (cls.root / "other").write_bytes(b"other held inode")
        (cls.root / "third").write_bytes(b"third held inode")

    def deletion_fixture(self):
        image = self.work / "delete-groups.img"
        if image.exists():
            return image
        shutil.copyfile(self.orphan_fixture(), image)
        # The existing independently checked target spreads across twenty
        # initialized allocation groups. Put a second linked inode in those
        # groups to exercise truncate cleanup while held deletions share its list.
        raw = image.read_bytes()
        u16 = lambda offset: struct.unpack_from("<H", raw, offset)[0]
        u32 = lambda offset: struct.unpack_from("<I", raw, offset)[0]
        block = 1024
        first, per_group = u32(1024 + 20), u32(1024 + 32)
        groups = (u32(1024 + 4) - first + per_group - 1) // per_group
        descriptor_size = u16(1024 + 254)
        points, commands = [], []
        for group in range(groups):
            descriptor = (first + 1) * block + group * descriptor_size
            if u16(descriptor + 18) & 2:
                continue
            bitmap = raw[u32(descriptor) * block:(u32(descriptor) + 1) * block]
            for bit in range(per_group):
                physical = first + group * per_group + bit
                if physical >= u32(1024 + 4) or bitmap[bit // 8] & (1 << (bit % 8)):
                    continue
                commands.extend((f"bmap /linked {len(points) * 2} {physical}", f"setb {physical}"))
                points.append(physical)
                break
            if len(points) == 20:
                break
        self.assertEqual(len(points), 20)
        commands.extend(("set_inode_field /linked size 39936", "set_inode_field /linked blocks 40"))
        script = self.work / "linked.commands"
        script.write_text("\n".join(commands) + "\n")
        run("debugfs", "-w", "-f", script, image)
        with image.open("r+b") as output:
            for index, physical in enumerate(points):
                output.seek(physical * block)
                output.write(bytes([(index * 2 * 13 + 97) % 256]) * block)
        repaired = subprocess.run(["e2fsck", "-fy", str(image)], capture_output=True)
        self.assertIn(repaired.returncode, (0, 1), repaired.stdout + repaired.stderr)
        value = self.work / "binary-xattr"
        value.write_bytes(bytes((i * 73) & 255 for i in range(600)))
        run("debugfs", "-w", "-R", f"ea_set -f {value} /target user.big", image)
        self.check(image)
        return image

    def invoke_delete(self, mode, scenario=0, image=None, output=None):
        original = self.deletion_fixture()
        image = image or original
        output = output or self.work / f"{mode}-{scenario}.img"
        result = run(self.harness, mode, scenario, image, output, original, env=self.environment, timeout=900)
        return output, result

    def test_large_unlink_and_rename_replacement_normal(self):
        for scenario in (0, 1):
            with self.subTest(scenario=scenario):
                self.invoke_delete("normal", scenario)

    def test_deferred_lifetime_recreate_middle_reclaim_and_linked_truncate(self):
        for scenario in (0, 1):
            with self.subTest(scenario=scenario):
                self.invoke_delete("deferred", scenario)

    def test_every_unlink_and_rename_replacement_write_flush_cut(self):
        for scenario in (0, 1):
            with self.subTest(scenario=scenario):
                _, result = self.invoke_delete("cuts", scenario)
                print(f"scenario={scenario}: " + result.stdout.decode().strip(), flush=True)

    def test_every_held_middle_reclaim_write_flush_cut(self):
        _, result = self.invoke_delete("heldcuts")
        print(result.stdout.decode().strip(), flush=True)

    def test_every_recovery_write_flush_cut_and_independent_linux_replay(self):
        source = self.deletion_fixture()
        before = source.read_bytes()[1024:2048]
        target_stat = run("debugfs", "-R", "stat /target", source).stdout
        source_stat = run("debugfs", "-R", "stat /source", source).stdout
        victim_sectors = int(re.search(rb"Blockcount:\s+(\d+)", target_stat)[1])
        source_number = int(re.search(rb"Inode:\s+(\d+)", source_stat)[1])
        for scenario in (0, 1):
            with self.subTest(scenario=scenario):
                pending, _ = self.invoke_delete("pending", scenario)
                _, result = self.invoke_delete("recovercuts", scenario, image=pending)
                print(f"scenario={scenario}: " + result.stdout.decode().strip(), flush=True)
                linux = self.work / f"linux-replay-{scenario}.img"
                shutil.copyfile(pending, linux)
                recovered = subprocess.run(["e2fsck", "-fy", str(linux)], capture_output=True)
                self.assertIn(recovered.returncode, (0, 1), recovered.stdout + recovered.stderr)
                self.check(linux)
                after = linux.read_bytes()[1024:2048]
                self.assertEqual(struct.unpack_from("<I", after, 12)[0],
                                 struct.unpack_from("<I", before, 12)[0] + victim_sectors // 2)
                self.assertEqual(struct.unpack_from("<I", after, 16)[0],
                                 struct.unpack_from("<I", before, 16)[0] + 1)
                target = run("debugfs", "-R", "stat /target", linux)
                if scenario:
                    self.assertIn(f"Inode: {source_number} ".encode(), target.stdout)
                else:
                    self.assertIn(b"File not found", target.stderr)

    def test_invalid_zero_link_and_malformed_orphan_chains_issue_no_writes(self):
        source = self.deletion_fixture()
        number = int(re.search(rb"Inode:\s+(\d+)", run("debugfs", "-R", "stat /target", source).stdout)[1])
        for case in ("cycle", "reserved", "range", "crc", "mode", "bitmap", "named"):
            with self.subTest(case=case):
                broken = self.work / f"bad-orphan-{case}.img"
                shutil.copyfile(source, broken)
                commands = [] if case == "named" else ["unlink /target"]
                commands.extend((f"set_inode_field <{number}> links_count 0",
                                 f"set_inode_field <{number}> dtime 0"))
                if case == "cycle":
                    commands.append(f"set_inode_field <{number}> dtime {number}")
                if case == "range":
                    commands.append(f"set_inode_field <{number}> dtime 4294967295")
                if case == "mode":
                    commands.append(f"set_inode_field <{number}> mode 020600")
                if case == "bitmap":
                    commands.append(f"freei <{number}>")
                commands.extend((f"set_super_value last_orphan {2 if case == 'reserved' else number}",
                                 "feature needs_recovery"))
                script = self.work / "invalid.commands"
                script.write_text("\n".join(commands) + "\n")
                run("debugfs", "-w", "-f", script, broken)
                if case == "crc":
                    data = bytearray(broken.read_bytes())
                    descriptor_size = struct.unpack_from("<H", data, 1024 + 254)[0]
                    inodes_per_group = struct.unpack_from("<I", data, 1024 + 40)[0]
                    group = (number - 1) // inodes_per_group
                    table = struct.unpack_from("<I", data, 2048 + group * descriptor_size + 8)[0]
                    inode_size = struct.unpack_from("<H", data, 1024 + 88)[0]
                    offset = table * 1024 + ((number - 1) % inodes_per_group) * inode_size
                    data[offset + 0x7C] ^= 1
                    broken.write_bytes(data)
                self.invoke_delete("reject", image=broken)


if __name__ == "__main__":
    unittest.main()
