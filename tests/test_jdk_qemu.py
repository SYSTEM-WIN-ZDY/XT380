"""Reject JIT acceptance evidence that never installed HelloWorld machine code."""
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path
import tempfile
import zipfile

from run_jdk_qemu import compiled_hello_methods, inspect_guest_jar, prepare_compile_output, prepare_empty_output, runtime_properties


class JdkCompilationEvidenceTests(unittest.TestCase):
    def test_empty_runtime_property_does_not_hide_filename_encoding(self):
        settings = runtime_properties('Property settings:\n    java.class.path = \n    sun.jnu.encoding = UTF-8\n')
        self.assertEqual(settings['java.class.path'], '')
        self.assertEqual(settings['sun.jnu.encoding'], 'UTF-8')

    def test_queued_or_failed_compilations_are_not_machine_code(self):
        log = """<hotspot_log>
          <task_queued compile_id='1' method='HelloWorld main ([Ljava/lang/String;)V'/>
          <task compile_id='1'><failure reason='compile failed'/></task>
          <nmethod compiler='c1' entry='0x1000' size='512' method='Other main ([Ljava/lang/String;)V'/>
          <nmethod compiler='c1' entry='0x0' size='512' method='HelloWorld main ([Ljava/lang/String;)V'/>
          <nmethod compiler='c2' entry='0x2000' size='0' method='HelloWorld main ([Ljava/lang/String;)V'/>
        </hotspot_log>"""
        self.assertEqual(compiled_hello_methods(log), [])

    def test_installed_c1_and_c2_methods_retain_code_addresses(self):
        log = """<hotspot_log>
          <nmethod compile_id='1' compiler='c1' level='3' entry='0x1000' size='1032'
                   method='HelloWorld main ([Ljava/lang/String;)V'/>
          <nmethod compile_id='2' compiler='c2' level='4' entry='0x2000' size='512'
                   method='HelloWorld main ([Ljava/lang/String;)V'/>
        </hotspot_log>"""
        methods = compiled_hello_methods(log)
        self.assertEqual([item['compiler'] for item in methods], ['c1', 'c2'])
        self.assertEqual([item['entry'] for item in methods], ['0x1000', '0x2000'])
        self.assertEqual([item['level'] for item in methods], ['3', '4'])

    def test_unclosed_log_is_not_accepted(self):
        with self.assertRaises(ET.ParseError):
            compiled_hello_methods('<hotspot_log><nmethod')


class GuestJavacOutputTests(unittest.TestCase):
    def test_prebuilt_class_cannot_satisfy_guest_compilation(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            output = home / 'javac-out'
            output.mkdir()
            previous = output / 'HelloWorld.class'
            previous.write_bytes(b'prebuilt')
            with self.assertRaisesRegex(ValueError, 'empty directory before boot'):
                prepare_compile_output(home, True)
            self.assertEqual(previous.read_bytes(), b'prebuilt')

    def test_symlink_cannot_redirect_the_guest_output(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            external = home / 'other'
            external.mkdir()
            (home / 'javac-out').symlink_to(external, target_is_directory=True)
            with self.assertRaisesRegex(ValueError, 'empty directory before boot'):
                prepare_compile_output(home, True)
            self.assertEqual(list(external.iterdir()), [])


class GuestJarEvidenceTests(unittest.TestCase):
    def make_jar(self, root, manifest, payload=b'guest bytecode'):
        path = root / 'HelloWorld.jar'
        with zipfile.ZipFile(path, 'w', compression=zipfile.ZIP_DEFLATED) as archive:
            archive.writestr('META-INF/MANIFEST.MF', manifest)
            archive.writestr('HelloWorld.class', payload)
        return path

    def test_executable_jar_contains_the_guest_class(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = self.make_jar(Path(temporary), 'Manifest-Version: 1.0\r\nMain-Class: HelloWorld\r\n\r\n')
            result = inspect_guest_jar(path, b'guest bytecode')
            self.assertEqual(result['main_class'], 'HelloWorld')
            self.assertEqual(result['class_compression'], zipfile.ZIP_DEFLATED)

    def test_entry_section_cannot_supply_the_application_main_class(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = self.make_jar(Path(temporary),
                                 'Manifest-Version: 1.0\r\n\r\nName: HelloWorld.class\r\nMain-Class: HelloWorld\r\n\r\n')
            with self.assertRaisesRegex(AssertionError, 'main entry'):
                inspect_guest_jar(path, b'guest bytecode')

    def test_other_bytecode_or_external_classpath_cannot_pass(self):
        for manifest, payload in (
            ('Main-Class: HelloWorld\r\n\r\n', b'prebuilt bytecode'),
            ('Main-Class: HelloWorld\r\nClass-Path: /apps/java\r\n\r\n', b'guest bytecode'),
        ):
            with self.subTest(manifest=manifest), tempfile.TemporaryDirectory() as temporary:
                path = self.make_jar(Path(temporary), manifest, payload)
                with self.assertRaises(AssertionError):
                    inspect_guest_jar(path, b'guest bytecode')

    def test_prebuilt_archive_cannot_satisfy_the_guest_jar_step(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            output = home / 'jar-out'
            output.mkdir()
            self.make_jar(output, 'Main-Class: HelloWorld\r\n\r\n')
            with self.assertRaisesRegex(ValueError, 'empty directory before boot'):
                prepare_empty_output(home, 'jar-out')


if __name__ == '__main__':
    unittest.main()
