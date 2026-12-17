# SPDX-License-Identifier: Apache-2.0
"""Reject false Maven acceptance and preserve TLS verification through proxy settings."""
from pathlib import Path
import tempfile
import unittest
import xml.etree.ElementTree as ET

import run_maven_qemu as maven


class MavenEvidenceTests(unittest.TestCase):
    def test_explicit_connect_proxy_and_no_tls_bypass(self):
        self.assertNotIn("proxies", maven.settings(None))
        text = maven.settings("http://10.0.2.2:7890")
        root = ET.fromstring(text)
        namespace = {"m": "http://maven.apache.org/SETTINGS/1.2.0"}
        entries = root.findall("m:proxies/m:proxy", namespace)
        self.assertEqual(len(entries), 2)
        self.assertEqual({entry.findtext("m:protocol", namespaces=namespace) for entry in entries}, {"http", "https"})
        self.assertNotIn("insecure", text)
        for invalid in ("https://10.0.2.2:7890", "http://user:secret@host:7890", "http://host/path", "file:///tmp/proxy"):
            with self.subTest(proxy=invalid), self.assertRaises(ValueError):
                maven.settings(invalid)

    def test_successful_tests_do_not_hide_abnormal_fork_exit(self):
        valid = "Tests run: 9, Failures: 0, Errors: 0, Skipped: 0\nBUILD SUCCESS\n"
        maven.check_build_output(valid)
        for bad in (valid + "[ERROR] fork failed\n", valid + "BYE_ACK timeout\n",
                    valid.replace("Skipped: 0", "Skipped: 1"), valid.replace("BUILD SUCCESS", "BUILD FAILURE")):
            with self.subTest(log=bad), self.assertRaises(AssertionError):
                maven.check_build_output(bad)

    def test_reports_require_every_real_test_without_failures_or_skips(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            root = ET.Element("testsuite", tests="9", failures="0", errors="0", skipped="0", time="1.0")
            for name in sorted(maven.TESTS):
                ET.SubElement(root, "testcase", name=name, classname="xj380.ledger.LedgerTest", time="0.1")
            report = work / "TEST-xj380.ledger.LedgerTest.xml"
            ET.ElementTree(root).write(report)
            self.assertEqual(maven.inspect_tests(work), sorted(maven.TESTS))
            for attribute in ("failures", "errors", "skipped"):
                root.set(attribute, "1")
                ET.ElementTree(root).write(report)
                with self.subTest(attribute=attribute), self.assertRaises(AssertionError):
                    maven.inspect_tests(work)
                root.set(attribute, "0")
            for element in (root, root[0]):
                previous = element.get("time")
                for invalid in ("-0.999", "nan"):
                    element.set("time", invalid)
                    ET.ElementTree(root).write(report)
                    with self.subTest(time=invalid), self.assertRaises(AssertionError):
                        maven.inspect_tests(work)
                element.set("time", previous)
            root[-1].set("name", root[0].get("name"))
            ET.ElementTree(root).write(report)
            with self.assertRaises(AssertionError):
                maven.inspect_tests(work)


if __name__ == "__main__":
    unittest.main()
