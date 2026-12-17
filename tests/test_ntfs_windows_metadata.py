# SPDX-License-Identifier: Apache-2.0
"""Regressions for compatibility failures found on real Windows-created NTFS."""
import unittest
import test_ntfs_metadata as metadata
from ntfs_metadata_fixture import record,attributes
from ntfs_windows_metadata_fixture import root_initializer,forbidden_utility_update


class WindowsMetadataTests(unittest.TestCase):
    prepare=metadata.NtfsMetadataTests.prepare
    execute=metadata.NtfsMetadataTests.execute

    @classmethod
    def setUpClass(cls):metadata.NtfsMetadataTests.setUpClass.__func__(cls)

    @classmethod
    def tearDownClass(cls):cls.temporary.cleanup()

    def utility(self,image):
        _,root=record(image,5)
        return next(a for _,a in attributes(root) if int.from_bytes(a[:4],'little')==0x100)

    def test_passive_root_initializer_survives_mutations_and_every_crash_cut(self):
        original=root_initializer(self.original);image=self.prepare(original);expected=self.utility(original)
        status=self.execute(image,'matrix','create');self.assertGreater(status['recovery_cases'],0,status)
        for operation in ('create','mkdir','pwrite','move'):
            self.assertEqual(self.execute(image,operation)['result'],0)
            self.assertEqual(self.utility(image.read_bytes()),expected)
        self.assertEqual(self.execute(image,'recover')['writes'],0)

    def test_nonempty_state_and_foreign_updates_are_refused_without_writes(self):
        for source,command in ((root_initializer(self.original,nonempty=True),'create'),
                               (forbidden_utility_update(root_initializer(self.original)),'recover')):
            with self.subTest(command=command):
                image=self.prepare(source);status=self.execute(image,command)
                self.assertEqual(status.get('result',status['open']),-95,status)
                self.assertEqual((status['writes'],status['flushes']),(0,0),status)
                self.assertEqual(image.read_bytes(),source)


if __name__=='__main__':unittest.main()
