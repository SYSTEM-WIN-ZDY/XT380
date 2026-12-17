"""Reject incomplete or failed guest evidence, even when a script prints a PASS marker."""
import json
from pathlib import Path
import tempfile
import unittest
import run_node_qemu as runner


class NodeEvidenceTests(unittest.TestCase):
    def test_compilation_status_stderr_and_guest_data_are_required(self):
        with tempfile.TemporaryDirectory(prefix="xj380-node-evidence-") as temporary:
            work = Path(temporary)
            home = work / "runtimeprobe"
            home.mkdir()
            script = "\n".join("CASE_PASS " + case for case in ("script", "timers", "files", "crypto"))
            script += "\nNODE_SCRIPT_PASS\n"
            (home / "version.txt").write_text("v24.22.3\n")
            (home / "script.txt").write_text(script)
            (home / "jit.txt").write_text(script + "[completed optimizing <JSFunction xj380HotLoop> (target TURBOFAN_JS)]\n")
            (home / "http.txt").write_text("NODE_HTTP_PASS requests=9\n")
            (home / "node-data.txt").write_text("Node.js on XJ380: 中文\n")
            (home / "http-count.txt").write_text("9\n")
            for name in ("version", "script", "jit", "http"):
                (home / (name + ".status")).write_text("0\n")
            for name in ("script", "jit", "http"):
                (home / (name + ".stderr")).write_text("")
            replies = [{"requests": index} for index in range(1, 10)]
            result = runner.inspect(work, {"version": "24.22.3"}, replies)
            self.assertEqual(len(result["jit_compilations"]), 1)
            for name, content in (("jit.txt", script + "[marking xj380HotLoop for optimization]\n"),
                                  ("http.status", "1\n"), ("script.stderr", "uncaught error\n"),
                                  ("node-data.txt", "stale guest output\n")):
                with self.subTest(file=name):
                    path = home / name
                    previous = path.read_text()
                    path.write_text(content)
                    with self.assertRaises(AssertionError):
                        runner.inspect(work, {"version": "24.22.3"}, replies)
                    path.write_text(previous)


if __name__ == "__main__":
    unittest.main()
