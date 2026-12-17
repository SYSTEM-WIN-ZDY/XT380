"""Check exception lifetime and cleanup when backtrace formatting runs out of memory."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class BrowserJsBacktraceOomTests(unittest.TestCase):
    def test_fault_injection_keeps_exception_alive_and_releases_temporaries(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-backtrace-oom-") as directory:
            work = Path(directory)
            engine = ROOT / "third_party/quickjs"
            flags = ["-std=c11", "-O1", "-g", "-fno-pie", "-fwrapv", "-D_GNU_SOURCE",
                     "-DCONFIG_XJ380_SINGLE_THREAD", '-DCONFIG_VERSION="2026-06-04"',
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                     "-I" + str(engine), "-include", str(ROOT / "user/browser/browser_js_math_redirect.h")]
            sources = [ROOT / "tests/browser_js_backtrace_oom_harness.c"]
            sources += [engine / name for name in ("libregexp.c", "libunicode.c", "cutils.c", "dtoa.c")]
            sources += [ROOT / "user/browser/browser_js_math.c"]

            def compile_one(source):
                output = work / (source.stem + ".o")
                source_flags = flags
                if source.name == "browser_js_math.c":
                    source_flags = flags[:-2] + ["-fno-builtin", "-ffp-contract=off"]
                build = subprocess.run(
                    [os.environ.get("CC", "gcc"), *source_flags, "-c", str(source), "-o", str(output)],
                    capture_output=True, text=True, timeout=120)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                return output

            with ThreadPoolExecutor(max_workers=4) as pool:
                objects = list(pool.map(compile_one, sources))
            executable = work / "backtrace-oom"
            link = subprocess.run([os.environ.get("CC", "gcc"), "-fsanitize=address,undefined", "-no-pie",
                                   *(str(path) for path in objects), "-lm", "-o", str(executable)],
                                  capture_output=True, text=True, timeout=30)
            self.assertEqual(link.returncode, 0, link.stdout + link.stderr)
            result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=30, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
            })
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("production QuickJS backtrace allocation faults: PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
