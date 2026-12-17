"""Reject incomplete runtime reports and JARs unrelated to guest compilation."""
import tempfile
from pathlib import Path
import subprocess
import unittest
import zipfile

from jdk_regression import CASES, STEPS, build_signal_probe, check_output, check_steps, compiled_methods, inspect_jar


def complete_output():
    return "\n".join(line for name in CASES for line in ("CASE_START " + name, "CASE_PASS " + name)) \
        + "\nJAVA_REGRESSION_PASS cases=6\n"


class JavaRegressionEvidenceTests(unittest.TestCase):
    def test_overwritten_or_out_of_order_combined_logs_cannot_pass(self):
        build = "".join(f"STEP_START {name}\nSTEP_PASS {name}\n" for name in STEPS[:-1])
        valid = build + "STEP_START run\n" + complete_output() + "STEP_PASS run\n"
        self.assertEqual(check_steps(valid), list(CASES))
        for invalid in (valid.replace("CASE_START packages\n", ""),
                        valid.replace("STEP_PASS run\n", "") + "STEP_FAIL run status=1\n",
                        build + "STEP_START run\nSTEP_PASS run\n" + complete_output(),
                        valid.replace("STEP_PASS compile-application\n", "")):
            with self.subTest(output=invalid), self.assertRaises(AssertionError):
                check_steps(invalid)

    def test_signal_probe_agrees_with_the_host_linux_abi(self):
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / 'signal-roundtrip'
            build_signal_probe(Path(__file__).with_name('linux_signal_roundtrip.S'), executable)
            result = subprocess.run([str(executable)], capture_output=True, text=True, check=True)
            self.assertIn('PASS: Linux signal restores RCX R11', result.stdout)

    def test_missing_duplicate_or_failed_cases_cannot_pass(self):
        valid = complete_output()
        self.assertEqual(check_output(valid), list(CASES))
        for invalid in (valid.replace("CASE_PASS threads\n", ""),
                        valid + "CASE_PASS threads\n", valid.replace("CASE_PASS files", "CASE_FAIL files"),
                        valid.replace("JAVA_REGRESSION_PASS cases=6", "")):
            with self.subTest(output=invalid), self.assertRaises(AssertionError):
                check_output(invalid)

    def test_archive_must_match_every_freshly_compiled_class(self):
        bytecode = b"\xca\xfe\xba\xbe\x00\x00\x00\x3d\x00\x01"
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            classes = root / 'classes'
            classes.mkdir()
            (classes / 'Main.class').write_bytes(bytecode)
            archive = root / 'app.jar'
            for payload in (bytecode, bytecode + b'stale'):
                with zipfile.ZipFile(archive, 'w') as output:
                    output.writestr('Main.class', payload)
                    output.writestr('META-INF/MANIFEST.MF', 'Manifest-Version: 1.0\r\n\r\n')
                if payload == bytecode:
                    self.assertIn('Main.class', inspect_jar(archive, classes)['classes'])
                else:
                    with self.assertRaisesRegex(AssertionError, 'differs from guest class'):
                        inspect_jar(archive, classes)

    def test_uncompiled_classes_in_an_archive_cannot_pass(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            classes = root / 'classes'
            classes.mkdir()
            bytecode = b"\xca\xfe\xba\xbe\x00\x00\x00\x3d\x00\x01"
            (classes / 'Main.class').write_bytes(bytecode)
            with zipfile.ZipFile(root / 'app.jar', 'w') as output:
                output.writestr('Main.class', bytecode)
                output.writestr('Unexpected.class', bytecode)
            with self.assertRaisesRegex(AssertionError, 'uncompiled JAR class'):
                inspect_jar(root / 'app.jar', classes)

    def test_jit_evidence_requires_both_compilers_on_the_application_entry(self):
        main = 'xj380.regression.RegressionMain main ([Ljava/lang/String;)V'
        first = f"<nmethod compiler='c1' entry='0x1000' size='100' method='{main}'/>"
        second = f"<nmethod compiler='c2' entry='0x2000' size='200' method='{main}'/>"
        self.assertEqual(len(compiled_methods('<hotspot_log>' + first + second + '</hotspot_log>')), 2)
        for records in (first, first + second.replace('0x2000', '0x0'),
                        first + second.replace('RegressionMain', 'OtherMain')):
            with self.subTest(records=records), self.assertRaisesRegex(AssertionError, 'C1/C2 machine code'):
                compiled_methods('<hotspot_log>' + records + '</hotspot_log>')


if __name__ == '__main__':
    unittest.main()
