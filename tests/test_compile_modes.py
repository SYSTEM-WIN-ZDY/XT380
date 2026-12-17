"""Check release and no-debug flags in both supported Ninja generators."""
import os
import importlib.util
from contextlib import redirect_stdout
import io
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
GENERATORS = (ROOT, ROOT / "OpenXJ380")
MODE_VARIABLES = ("XJ380_FINAL_RELEASE_MODE", "XJ380_NODEBUG_MODE")
sys.path.insert(0, str(ROOT))


def generate_graph(base: Path, mode: str | None = None) -> str:
    environment = os.environ.copy()
    for name in (*MODE_VARIABLES, "OPT_LEVEL", "CONFIG_BUILD_EDITION_RELEASE"):
        environment.pop(name, None)
    environment["OPT_LEVEL"] = "0"
    if mode:
        environment[mode] = "1"

    with tempfile.TemporaryDirectory(prefix="xj380-compile-mode-") as temporary:
        output = Path(temporary) / "build.ninja"
        subprocess.run(
            [sys.executable, str(base / "tools/gen_ninja.py"), "--out", str(output)],
            cwd=base,
            env=environment,
            check=True,
            capture_output=True,
            text=True,
            timeout=60,
        )
        return output.read_text(encoding="utf-8")


def load_build_script(base: Path):
    spec = importlib.util.spec_from_file_location(f"compile_mode_build_{base.name}", base / "tools/ninja_build.py")
    build = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(build)
    return build


class CompileModeTests(unittest.TestCase):
    def test_final_release_forces_level_two_and_keeps_debug_info(self) -> None:
        for base in GENERATORS:
            with self.subTest(generator=base.name):
                graph = generate_graph(base, "XJ380_FINAL_RELEASE_MODE")
                self.assertIn("OPT_LEVEL = 2\n", graph)
                self.assertIn("MODE_OPT_FLAG = -O2\n", graph)
                self.assertIn("HOST_OPT_FLAG = -O2\n", graph)
                self.assertIn("DEBUG_FLAG = -g\n", graph)
                self.assertIn("EDITION_FLAGS = -DCONFIG_BUILD_EDITION_RELEASE\n", graph)
                self.assertIn("RUST_DEBUG_FLAGS = -C debuginfo=2\n", graph)
                for variable in ("C_FLAGS", "CPP_FLAGS", "BOOT_C_FLAGS", "KMOD_CFLAGS", "KMOD_CXXFLAGS"):
                    with self.subTest(generator=base.name, variable=variable):
                        flags = next(line for line in graph.splitlines() if line.startswith(f"{variable} = "))
                        self.assertIn("$EDITION_FLAGS", flags)

    def test_nodebug_forces_level_two_and_omits_debug_info(self) -> None:
        for base in GENERATORS:
            with self.subTest(generator=base.name):
                graph = generate_graph(base, "XJ380_NODEBUG_MODE")
                self.assertIn("OPT_LEVEL = 2\n", graph)
                self.assertIn("MODE_OPT_FLAG = -O2\n", graph)
                self.assertIn("HOST_OPT_FLAG = -O2\n", graph)
                self.assertIn("DEBUG_FLAG = \n", graph)
                self.assertIn("EDITION_FLAGS = \n", graph)
                self.assertIn("RUST_DEBUG_FLAGS = -C debuginfo=0\n", graph)
                self.assertNotIn(" -g ", graph)

    def test_unset_modes_preserve_existing_optimization_and_debug_flags(self) -> None:
        for base in GENERATORS:
            with self.subTest(generator=base.name):
                graph = generate_graph(base)
                self.assertIn("OPT_LEVEL = 0\n", graph)
                self.assertIn("MODE_OPT_FLAG = \n", graph)
                self.assertIn("HOST_OPT_FLAG = -O0\n", graph)
                self.assertIn("DEBUG_FLAG = -g\n", graph)
                self.assertIn("EDITION_FLAGS = \n", graph)
                self.assertIn("RUST_DEBUG_FLAGS = -C debuginfo=2\n", graph)

    def test_compile_modes_preserve_qemu_arguments(self) -> None:
        for base in GENERATORS:
            build = load_build_script(base)
            for overrides in ({}, {"KVM": "0", "DEBUG": "1", "SUDO": "0", "SMP": "2", "DISPLAY_BACKEND": "none"}):
                environment = {"AUDIO_BACKEND": "none", "HDA_CODEC": "hda-output",
                               "OVMF_FIRMWARE": str(ROOT / "OVMF.fd"), **overrides}
                with self.subTest(generator=base.name, overrides=overrides), \
                     mock.patch.dict(os.environ, environment, clear=True):
                    arguments = shlex.split(build.qemu_cmd())
                    self.assertEqual("--enable-kvm" in arguments, not overrides)
                    for mode in MODE_VARIABLES:
                        with self.subTest(mode=mode), mock.patch.dict(os.environ, {mode: "1"}):
                            self.assertEqual(arguments, shlex.split(build.qemu_cmd()))

    def test_check_command_uses_the_selected_optimization_and_debug_flags(self) -> None:
        modes = (
            (None, "-O0", True),
            ("XJ380_FINAL_RELEASE_MODE", "-O2", True),
            ("XJ380_NODEBUG_MODE", "-O2", False),
        )
        for base in GENERATORS:
            build = load_build_script(base)
            for mode, optimization, has_debug_info in modes:
                environment = {mode: "1"} if mode else {}
                with self.subTest(generator=base.name, mode=mode), \
                     mock.patch.dict(os.environ, environment, clear=True), \
                     mock.patch.object(build, "root_sources", return_value=([base / "check.c"],
                                                                             [base / "check.cpp"],
                                                                             [base / "check.h"])), \
                     mock.patch.object(build, "run") as run, \
                     redirect_stdout(io.StringIO()):
                    build.check_sources()

                compiler_arguments = [call.args[0][3:] for call in run.call_args_list]
                self.assertEqual(len(compiler_arguments), 3 if base == ROOT else 2)
                for arguments in compiler_arguments:
                    self.assertIn(optimization, arguments)
                    self.assertEqual("-g" in arguments, has_debug_info)


if __name__ == "__main__":
    unittest.main()
