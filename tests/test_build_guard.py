"""Exercise the real project pause guard entirely in disposable Ninja projects."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

GRAPH = """rule make
  command = python3 -c "from pathlib import Path; Path('$out').write_text('built')"
rule cleanup
  command = python3 -c "from pathlib import Path; Path('product').unlink(); Path('clean-ran').touch()"
build product: make
build dead: make
build clean: cleanup
default product
"""

PREFLIGHT = """rule preflight
  command = python3 tools/gen_ninja.py --out build.ninja --fail-if-changed
  generator = 1
  restat = 1
build always_refresh_manifest: phony
build .preflight: preflight always_refresh_manifest
"""


class BuildGuardTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Resolve the system executable without selecting the new project wrapper.
        executable = shutil.which("ninja", path=os.defpath)
        if not executable or Path(executable).resolve() == (ROOT / "ninja").resolve():
            raise unittest.SkipTest("A system Ninja executable is required")
        cls.real_ninja = str(Path(executable).resolve())

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="xj380-build-guard-")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.project = self.work / "project"
        (self.project / "tools").mkdir(parents=True)
        for relative in ("ninja", "tools/build_guard.py", "tools/gen_ninja.py", "tools/ninja_build.py"):
            shutil.copy2(ROOT / relative, self.project / relative)
        if (ROOT / "tools/__init__.py").exists():
            shutil.copy2(ROOT / "tools/__init__.py", self.project / "tools/__init__.py")
        self.wrapper = self.project / "ninja"
        self.marker = self.project / ".dontclean"
        self.manifest = self.project / "build.ninja"
        self.manifest.write_text(GRAPH)
        (self.project / "sentinel").write_text("preserve this file")
        (self.project / "product").write_text("preserve this output")
        self.environment = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")

    def run_command(self, arguments, cwd=None, environment=None):
        return subprocess.run([str(value) for value in arguments], cwd=cwd or self.project,
                              env=environment or self.environment, capture_output=True, text=True, timeout=15)

    def assert_locked(self, result, ninja_capture=False):
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        # Ninja buffers a failing subprocess's stderr into its own stdout.
        diagnostic = result.stdout + result.stderr if ninja_capture else result.stderr
        self.assertIn(".dontclean", diagnostic)
        self.assertIn("项目正在使用", diagnostic)

    def snapshot(self, paths=None):
        paths = paths or (self.manifest, self.project / "sentinel", self.project / "product")
        return {str(path): (path.read_bytes(), path.stat().st_mtime_ns) for path in paths}

    def fake_ninja(self, exit_code=0):
        directory = self.work / "real-bin"
        directory.mkdir(exist_ok=True)
        executable = directory / "ninja"
        called = self.work / "ninja-called.json"
        executable.write_text(
            "#!" + sys.executable + "\nimport json,os,sys\nfrom pathlib import Path\n"
            + "Path(" + repr(str(called)) + ").write_text(json.dumps({'args':sys.argv[1:],'cwd':os.getcwd()}))\n"
            + "raise SystemExit(" + str(exit_code) + ")\n")
        executable.chmod(0o755)
        environment = dict(self.environment, PATH=str(directory) + os.pathsep + os.defpath)
        return environment, called

    def guarded_graph(self):
        self.manifest.write_text(PREFLIGHT + GRAPH.replace("build product: make", "build product: make || .preflight")
                                 .replace("build clean: cleanup", "build clean: cleanup || .preflight"))

    def test_locked_wrapper_rejects_build_clean_tools_dry_run_and_help_before_exec(self):
        environment, called = self.fake_ninja()
        self.marker.touch()
        before = self.snapshot()
        for arguments in (("product",), ("clean",), ("-t", "clean"), ("-t", "cleandead"),
                          ("-n",), ("--help",)):
            with self.subTest(arguments=arguments):
                self.assert_locked(self.run_command([self.wrapper, *arguments], environment=environment))
                self.assertFalse(called.exists(), "The real Ninja must not start while locked")
                self.assertEqual(self.snapshot(), before)
                self.assertFalse((self.project / "clean-ran").exists())

    def test_any_marker_entry_blocks_including_directory_and_dangling_symlink(self):
        environment, called = self.fake_ninja()
        for kind in ("file", "directory", "dangling symlink"):
            with self.subTest(kind=kind):
                if kind == "file":
                    self.marker.touch()
                elif kind == "directory":
                    self.marker.mkdir()
                else:
                    self.marker.symlink_to(self.work / "nonexistent-target")
                self.assert_locked(self.run_command([self.wrapper, "--version"], environment=environment))
                self.assertFalse(called.exists())
                if kind == "directory":
                    self.marker.rmdir()
                else:
                    self.marker.unlink()

    def test_unlock_allows_real_small_graph_build_and_both_clean_forms(self):
        real_directory = self.work / "system-bin"
        real_directory.mkdir()
        (real_directory / "ninja").symlink_to(self.real_ninja)
        environment = dict(self.environment, PATH=str(real_directory) + os.pathsep + os.defpath)
        self.marker.touch()
        self.assert_locked(self.run_command([self.wrapper, "product"], environment=environment))
        self.marker.unlink()
        (self.project / "product").unlink()
        for arguments, present in ((("product",), True), (("clean",), False),
                                   (("product",), True), (("-t", "clean"), False)):
            with self.subTest(arguments=arguments):
                result = self.run_command([self.wrapper, *arguments], environment=environment)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual((self.project / "product").exists(), present)
        self.assertTrue((self.project / "clean-ran").exists())
        self.assertEqual((self.project / "sentinel").read_text(), "preserve this file")

    def test_path_self_and_symlink_are_skipped_with_arguments_and_exit_code_preserved(self):
        environment, called = self.fake_ninja(exit_code=37)
        alias = self.work / "wrapper-alias"
        alias.mkdir()
        (alias / "ninja").symlink_to(self.wrapper)
        environment["PATH"] = os.pathsep.join((str(self.project), str(alias), environment["PATH"]))
        arguments = ["-C", "directory with spaces", "-n", "-t", "commands", "product"]
        result = self.run_command([self.wrapper, *arguments], environment=environment)
        self.assertEqual(result.returncode, 37, result.stdout + result.stderr)
        self.assertEqual(json.loads(called.read_text()), {"args": arguments, "cwd": str(self.project)})

    def test_root_lock_applies_from_other_cwd_and_with_ninja_C_option(self):
        environment, called = self.fake_ninja()
        outside = self.work / "outside"
        outside.mkdir()
        self.marker.touch()
        before = self.snapshot()
        for arguments in (("clean",), ("-C", str(self.project), "-t", "clean")):
            with self.subTest(arguments=arguments):
                self.assert_locked(self.run_command([self.wrapper, *arguments], cwd=outside,
                                                   environment=environment))
                self.assertFalse(called.exists())
                self.assertEqual(self.snapshot(), before)

    def test_direct_generator_rejects_before_discovery_or_manifest_writes(self):
        self.marker.touch()
        output = self.work / "new-manifest.ninja"
        before = self.snapshot()
        # The copied project intentionally lacks provider/toolchain inputs. A
        # late guard would report those failures instead of the pause marker.
        result = self.run_command([sys.executable, self.project / "tools/gen_ninja.py", "--out", output],
                                  cwd=self.work)
        self.assert_locked(result)
        self.assertFalse(output.exists())
        self.assertEqual(self.snapshot(), before)

    def test_locked_cli_imports_create_no_project_bytecode_cache(self):
        environment = dict(self.environment)
        environment.pop("PYTHONDONTWRITEBYTECODE", None)
        environment.pop("PYTHONPYCACHEPREFIX", None)
        self.assertFalse(list(self.project.rglob("__pycache__")))
        self.marker.touch()
        before = self.snapshot()
        commands = ([self.wrapper, "clean"],
                    [sys.executable, self.project / "tools/gen_ninja.py", "--out", self.work / "new.ninja"],
                    [sys.executable, self.project / "tools/ninja_build.py", "clean"])
        for command in commands:
            with self.subTest(command=command):
                self.assert_locked(self.run_command(command, environment=environment))
                self.assertFalse(list(self.project.rglob("__pycache__")))
                self.assertFalse(list(self.project.rglob("*.pyc")))
                self.assertFalse((self.work / "new.ninja").exists())
                self.assertEqual(self.snapshot(), before)

    def test_direct_dispatcher_and_imported_clean_preserve_every_clean_output(self):
        outputs = [self.project / name for name in ("out/payload", "XJ380.img", "serial.log",
                                                    "kernel/build_config.h")]
        for path in outputs:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("must survive")
        self.marker.touch()
        before = self.snapshot([self.manifest, *outputs])
        commands = ([sys.executable, self.project / "tools/ninja_build.py", "clean"],
                    [sys.executable, "-c", "import sys;sys.path.insert(0,'tools');"
                     "import ninja_build;ninja_build.clean()"])
        for command in commands:
            with self.subTest(command=command):
                self.assert_locked(self.run_command(command))
                self.assertEqual(self.snapshot([self.manifest, *outputs]), before)

    def test_plain_ninja_forced_preflight_blocks_uptodate_output_and_custom_clean(self):
        self.guarded_graph()
        self.marker.touch()
        before = self.snapshot()
        for target in ("product", "clean"):
            with self.subTest(target=target):
                self.assert_locked(self.run_command([self.real_ninja, target]), ninja_capture=True)
                self.assertEqual(self.snapshot(), before)
                self.assertFalse((self.project / "clean-ran").exists())

    def test_missing_system_ninja_is_reported_but_lock_takes_precedence(self):
        environment = dict(self.environment, PATH=str(self.project))
        # Invoke Python directly so this test isolates Ninja lookup from the
        # executable wrapper's /usr/bin/env shebang lookup.
        result = self.run_command([sys.executable, self.wrapper, "--version"], environment=environment)
        self.assertEqual(result.returncode, 127, result.stdout + result.stderr)
        self.assertIn("Ninja", result.stderr)
        self.marker.touch()
        self.assert_locked(self.run_command([sys.executable, self.wrapper, "--version"],
                                           environment=environment))

    def test_raw_ninja_builtin_bypass_is_an_explicit_boundary(self):
        # These destructive commands operate only on this disposable fixture.
        # They document why the wrapper is required in addition to preflight.
        self.guarded_graph()
        self.marker.touch()
        result = self.run_command([self.real_ninja, "-t", "clean"])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse((self.project / "product").exists())
        self.assertNotIn("项目正在使用", result.stdout + result.stderr)
        for arguments in (("-n", "product"), ("--help",)):
            result = self.run_command([self.real_ninja, *arguments])
            self.assertNotIn("项目正在使用", result.stdout + result.stderr)
            self.assertFalse((self.project / "product").exists())
            if arguments[0] == "-n":
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            else:
                self.assertIn("usage: ninja", result.stdout + result.stderr)
        self.marker.unlink()
        self.manifest.write_text(GRAPH)
        result = self.run_command([self.real_ninja, "product", "dead"])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.guarded_graph()
        self.manifest.write_text(self.manifest.read_text().replace("build dead: make\n", ""))
        self.marker.touch()
        result = self.run_command([self.real_ninja, "-t", "cleandead"])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse((self.project / "dead").exists())
        self.assertTrue((self.project / "product").exists())
        self.assertNotIn("项目正在使用", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
