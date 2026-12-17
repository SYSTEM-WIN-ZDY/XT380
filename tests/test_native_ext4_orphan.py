# SPDX-License-Identifier: Apache-2.0
"""Durable final-size truncate intent, bounded cleanup and Linux orphan recovery."""
from pathlib import Path
import subprocess
import shutil
import unittest
from test_native_ext4_mapping import NativeExt4MappingFixture as _MappingFixture, run


class NativeExt4OrphanTests(_MappingFixture):
    def test_large_truncate_orphan_intent_every_io_prefix_and_linux_recovery(self):
        source = self.orphan_fixture()
        output = self.work / "orphan-recovered.img"
        self.invoke("orphancuts", 20, source, output)
        self.check(output)
        # Recover the committed intent directly with Linux, before this native
        # writer has performed any of its cleanup transactions.
        pending = Path(str(output) + ".linux-pending")
        native_pending = self.work / "native-recovery-pending.img"
        shutil.copyfile(pending, native_pending)
        self.invoke("recovercuts", 0, native_pending, self.work / "recovery-cuts.img")
        recovered = subprocess.run(["e2fsck", "-fy", str(pending)], capture_output=True)
        self.assertIn(recovered.returncode, (0, 1), recovered.stdout + recovered.stderr)
        self.check(pending)
        stat = run("debugfs", "-R", "stat /target", pending).stdout
        self.assertIn(b"Size: 777", stat)
        self.assertIn(b"Blockcount: 2", stat)


    def test_invalid_orphan_cycle_and_reserved_head_issue_no_writes(self):
        source = self.orphan_fixture()
        for head, next_inode in ((12, 12), (2, 0)):
            with self.subTest(head=head):
                broken = self.work / f"invalid-orphan-{head}.img"
                shutil.copyfile(source, broken)
                run("debugfs", "-w", "-R", f"set_inode_field /target dtime {next_inode}", broken)
                run("debugfs", "-w", "-R", f"set_super_value last_orphan {head}", broken)
                run("debugfs", "-w", "-R", "feature needs_recovery", broken)
                self.invoke("rejectorphan", 0, broken, self.work / "unused.img")

    def test_torn_orphan_head_bytes_and_split_file_size_words(self):
        source = self.orphan_fixture(high_inode=True)
        self.invoke("orphantorn", 20, source, self.work / "orphan-torn.img")
        self.check(self.work / "orphan-torn.img")


if __name__ == "__main__":
    unittest.main()
