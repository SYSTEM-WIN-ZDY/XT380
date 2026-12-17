"""Check common-module ownership, both build graphs, and staged module modes."""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
COMMON = ("e1000", "rtl8139", "virtio-net", "wifi", "netserver", "xhci")


def load_tool(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class KmodUnificationTests(unittest.TestCase):
    def test_common_sources_have_one_owner(self):
        for name in (*COMMON, "dlinker_test"):
            self.assertFalse((ROOT / "kmod" / name).exists())
            self.assertTrue((ROOT / "OpenXJ380/kmod" / name).is_dir())
        self.assertTrue((ROOT / "kmod/graphics/graphics.cpp").is_file())
        self.assertFalse((ROOT / "OpenXJ380/kmod/graphics").exists())
        self.assertFalse((ROOT / "kmod/graphics/gpu").exists())
        self.assertEqual((ROOT / "kmod/gpu/sources.txt").read_bytes(),
                         (ROOT / "OpenXJ380/kmod/gpu/sources.txt").read_bytes())

    def test_both_graphs_build_the_same_common_sources_in_both_xhci_modes(self):
        for builtin in ("0", "1"):
            graphs = []
            for parent in (True, False):
                checkout = ROOT if parent else ROOT / "OpenXJ380"
                base = "OpenXJ380/" if parent else ""
                with tempfile.TemporaryDirectory(prefix="xj380-kmod-graph-") as temporary:
                    manifest = Path(temporary) / "build.ninja"
                    subprocess.run(
                        [sys.executable, "tools/gen_ninja.py", "--out", str(manifest)],
                        cwd=checkout, env={**os.environ, "BUILTIN_XHCI": builtin, "GPU_MODULE": "1"}, check=True,
                    )
                    text = manifest.read_text()
                with self.subTest(parent=parent, builtin=builtin):
                    for name in COMMON:
                        self.assertEqual(text.count(f"build out/{name}.sys: kmod_link "), 1)
                    self.assertEqual("build out/graphics.sys:" in text, parent)
                    self.assertEqual(text.count("build out/gpu.sys: kmod_link "), 1)
                    self.assertIn("gpu_kmod_cxx kmod/gpu/module.cpp", text)
                    self.assertNotIn("OpenXJ380/kmod/gpu/", text)
                    self.assertIn(f"BUILTIN_XHCI = {builtin}\n", text)
                    config_rule = text.split("rule gen_config\n", 1)[1].split("\n\n", 1)[0]
                    self.assertIn("CONFIG_KERNEL_BUILTIN_XHCI '$BUILTIN_XHCI", config_rule)
                    self.assertNotIn("$${BUILTIN_XHCI", config_rule)
                    self.assertIn(f"{base}tools/kernel_modules.py", text.split("build build.ninja:")[1].splitlines()[0])
                    rule = text.split("rule kmod_cxx\n", 1)[1].split("\n\n", 1)[0]
                    self.assertIn(f"-I./{base}include -MF", rule)
                    if parent:
                        self.assertNotIn("-I./include ", rule)
                    edges = []
                    builtin_edges = []
                    for line in text.splitlines():
                        if not line.startswith("build ") or ": " not in line:
                            continue
                        output, inputs = line[6:].split(": ", 1)
                        rule_name, *sources = inputs.split()
                        if rule_name in ("kmod_cxx", "netserver_cc", "netserver_cxx"):
                            source = sources[0]
                            self.assertTrue(source.startswith(base + "kmod/"), line)
                            edges.append((output, rule_name, source.removeprefix(base)))
                        if rule_name == "root_cxx" and any(source.endswith("kmod/xhci/xhci.cpp") for source in sources):
                            builtin_edges.append(output)
                    self.assertEqual(len(builtin_edges), int(builtin))
                    self.assertTrue(any(source.endswith("lwip/core/ipv6/nd6.c") for _, _, source in edges))
                    self.assertTrue(any(source.endswith("arch/utils.cpp") for _, _, source in edges))
                    graphs.append(edges)
            if len(graphs) == 2:
                self.assertEqual(graphs[0], graphs[1])

    def test_gpu_switch_only_disables_the_standalone_module(self):
        for parent in (True, False):
            checkout = ROOT if parent else ROOT / "OpenXJ380"
            with self.subTest(parent=parent), tempfile.TemporaryDirectory() as temporary:
                manifest = Path(temporary) / "build.ninja"
                subprocess.run([sys.executable, "tools/gen_ninja.py", "--out", str(manifest)],
                               cwd=checkout, env={**os.environ, "GPU_MODULE": "0"}, check=True)
                text = manifest.read_text()
                self.assertEqual("build out/gpu.sys:" in text, parent)
                self.assertEqual("kernel/gpu_platform.cpp" in text, parent)

    def test_staging_uses_the_common_list_and_replaces_legacy_modules(self):
        for parent in (True, False):
            checkout = ROOT if parent else ROOT / "OpenXJ380"
            staging = load_tool(f"staging_{parent}", checkout / "tools/ninja_build.py")
            for builtin in ("0", "1"):
                with self.subTest(parent=parent, builtin=builtin), tempfile.TemporaryDirectory() as temporary:
                    fixture = Path(temporary)
                    project, image = fixture / "project", fixture / "image"
                    (project / "out").mkdir(parents=True)
                    destination = image / "system/mod"
                    destination.mkdir(parents=True)
                    for name in (*COMMON, "gpu", "graphics"):
                        (project / "out" / f"{name}.sys").write_bytes(name.encode())
                        (destination / f"{name}.km").write_bytes(b"legacy")
                    (project / "out/unmanaged.sys").write_bytes(b"not in manifest")
                    (destination / "xhci.sys").write_bytes(b"stale")
                    for name in staging.KERNEL_MODULES.GPU_LICENSE_FILES:
                        license = project / "kmod/gpu" / name
                        license.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(ROOT / "kmod/gpu" / name, license)
                    with mock.patch.object(staging, "ROOT", project), \
                         mock.patch.dict(os.environ, BUILTIN_XHCI=builtin, GPU_MODULE="1"):
                        staging.copy_modules(image)
                    expected = {f"{name}.sys" for name in COMMON if name != "xhci" or builtin == "0"}
                    expected.add("gpu.sys")
                    if parent:
                        expected.add("graphics.sys")
                    self.assertEqual({path.name for path in destination.glob("*.sys")}, expected)
                    for name in COMMON:
                        self.assertFalse((destination / f"{name}.km").exists())
                    for name in expected:
                        self.assertEqual((destination / name).read_bytes(), name.removesuffix(".sys").encode())
                    if not parent:
                        license_dir = image / staging.KERNEL_MODULES.GPU_LICENSE_DESTINATION
                        self.assertTrue((license_dir / "LICENSE").is_file())
                        with mock.patch.object(staging, "ROOT", project), \
                             mock.patch.dict(os.environ, BUILTIN_XHCI=builtin, GPU_MODULE="0"):
                            staging.copy_modules(image)
                        self.assertFalse((destination / "gpu.sys").exists())
                        self.assertFalse(license_dir.exists())


if __name__ == "__main__":
    unittest.main()
