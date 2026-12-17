"""Validate installed application boundaries and the paths consumed at runtime."""
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("layout_staging", ROOT / "tools/ninja_build.py")
build = importlib.util.module_from_spec(spec)
spec.loader.exec_module(build)


class ImageLayoutTests(unittest.TestCase):
    def stage(self, destination, installer=False):
        copy = build.cp

        def copy_artifact(source, target):
            source, target = Path(source), Path(target)
            if source.parent == ROOT / "out":
                if target.is_dir():
                    target /= source.name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(b"\x7fELF fixture: " + source.name.encode())
            else:
                copy(source, target)

        with mock.patch.object(build, "cp", side_effect=copy_artifact), \
             mock.patch.object(build, "stage_terminal_runtime"), \
             mock.patch.object(build, "verify_terminal_runtime"), \
             mock.patch.dict(os.environ, {"BF_DIR": str(destination / "no-bf")}):
            if installer:
                run = build.run

                def run_staging(arguments, **kwargs):
                    if len(arguments) > 1 and arguments[1] == "tools/make_pak.py":
                        return
                    run(arguments, **kwargs)

                with mock.patch.dict(os.environ, {"INSTALLER_ROOT": str(destination)}), \
                     mock.patch.object(build, "run", side_effect=run_staging):
                    build.installer_root_stage()
            else:
                build.stage_full_system(destination, include_linux_compat=False)

    def test_runtime_paths_exist_in_private_application_directories(self):
        with tempfile.TemporaryDirectory(prefix="xj380-layout-") as temporary:
            image = Path(temporary) / "image"
            self.stage(image)
            self.assertTrue((image / "config/network").is_dir())
            self.assertEqual((image / "config/README.md").read_bytes(), (ROOT / "docs/CONFIG.md").read_bytes())
            self.assertFalse(list((image / "config/network").iterdir()))
            # Scan the runtime consumers rather than duplicating a staging list.
            for directory in ("user", "graphics", "special", "driver", "OpenXJ380/kernel"):
                for source in (ROOT / directory).rglob("*"):
                    if source.suffix not in (".cpp", ".h", ".rs") or "third_party" in source.parts:
                        continue
                    text = source.read_text(errors="replace")
                    paths = re.findall(r'"(/apps/(?:system|builtin|xingji-pinyin)/[^"\\]*\.elf)(?:\\0)?"', text)
                    for path in paths:
                        # Legacy names occur only in persisted-path migrations.
                        if source in (ROOT / "graphics/ime/platform.cpp", ROOT / "OpenXJ380/kernel/user/runfile.cpp") and path in (
                            "/apps/system/inmeth_pinyin.elf", "/apps/system/inmeth_pinyin/inmeth_pinyin.elf",
                            "/apps/xingji-pinyin/inmeth_pinyin/inmeth_pinyin.elf",
                            "/apps/xingji-pinyin/settings/settings.elf"
                        ):
                            continue
                        with self.subTest(source=str(source.relative_to(ROOT)), path=path):
                            installed = image / path.lstrip("/")
                            self.assertTrue(installed.is_file())
                            if installed.parent != image / "apps/xingji-pinyin":
                                self.assertEqual(installed.parent.name, installed.stem)
            for executable in (image / "apps").rglob("*.elf"):
                if executable.parent == image / "apps/xingji-pinyin":
                    self.assertEqual({p.name for p in executable.parent.glob("*.elf")},
                                     {"inmeth_pinyin.elf", "settings.elf"})
                elif executable.parent == image / "apps/native-dynamic-demo":
                    # The three existing native loader/TLS demos deliberately
                    # share their documented application boundary.
                    self.assertEqual({p.name for p in executable.parent.glob("*.elf")},
                                     {"native-dynamic-demo.elf", "native-tls-demo.elf", "native-cxx-tls-demo.elf"})
                else:
                    self.assertEqual(len(list(executable.parent.glob("*.elf"))), 1)
            self.assertFalse((image / "apps/xingji-pinyin/inmeth_pinyin").exists())
            self.assertFalse((image / "apps/xingji-pinyin/settings").exists())
            self.assertTrue((image / "apps/permission-demo/permission-demo.elf").is_file())
            self.assertEqual((image / "apps/permission-demo/README.md").read_bytes(),
                             (ROOT / "docs/PERMISSIONS_TESTING.md").read_bytes())
            self.assertFalse((image / "mod").exists())
            self.assertTrue((image / "system/mod/gpu.sys").is_file())
            self.assertTrue((image / "system/mod/graphics.sys").is_file())
            self.check_gpu_licenses(image)
            for path in ("font/XJ380F.ttf", "font/XJ380C.ttf", "font/XJ380L.ttf", "font/XJ380B.ttf", "foxland/peek.png",
                         "icon/xphoton.png", "theme/skyglass/top.png", "xj380.png", "xingji.png"):
                self.assertTrue((image / "system/resources" / path).is_file(), path)
            for old in ("font", "icon", "theme", "foxland", "xj380.png", "xingji.png"):
                self.assertFalse((image / "system" / old).exists(), old)
            self.assertTrue((image / "system/licenses/fonts/FONTS.json").is_file())

    def test_installer_uses_the_same_private_directories_and_resources(self):
        with tempfile.TemporaryDirectory(prefix="xj380-installer-layout-") as temporary:
            image = Path(temporary) / "image"
            self.stage(image, installer=True)
            self.assertTrue((image / "config/network").is_dir())
            self.assertEqual((image / "config/README.md").read_bytes(), (ROOT / "docs/CONFIG.md").read_bytes())
            for name in ("gpu.sys", "graphics.sys"):
                self.assertTrue((image / "system/mod" / name).is_file())
            self.check_gpu_licenses(image)
            for path in ("apps/installer/installer.elf", "apps/system/shell/shell.elf",
                         "apps/system/filedlg/filedlg.elf", "system/resources/font/XJ380F.ttf",
                         "system/resources/font/XJ380L.ttf", "system/resources/font/XJ380B.ttf",
                         "system/resources/theme/skyglass/top.png", "system/resources/icon/folder.png"):
                self.assertTrue((image / path).is_file(), path)

    def check_gpu_licenses(self, image):
        for name in build.KERNEL_MODULES.GPU_LICENSE_FILES:
            self.assertEqual((image / "system/licenses/graphics-gpu" / name).read_bytes(),
                             (ROOT / "kmod/gpu" / name).read_bytes())

    def test_persisted_file_associations_follow_only_installed_applications(self):
        source = (ROOT / "OpenXJ380/kernel/user/runfile.cpp").read_text()
        code = source[source.index("static bool migrate_runfile_app("):source.index("bool init_user_runfile(")]
        harness = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
struct Node { int type; };
using vfs_node_t = Node *;
static constexpr int file_dir = 2;
static Node executable = {0};
static vfs_node_t vfs_open(const char *path)
{
    return !strcmp(path, "/apps/builtin/texter/texter.elf") ||
           !strcmp(path, "/apps/system/fmanager/fmanager.elf") ||
           !strcmp(path, "/apps/xingji-pinyin/inmeth_pinyin.elf") ||
           !strcmp(path, "/apps/xingji-pinyin/settings.elf") ||
           !strcmp(path, "/apps/xingji-pinyin/inmeth_pinyin/inmeth_pinyin.elf") ||
           !strcmp(path, "/apps/xingji-pinyin/settings/settings.elf") ? &executable : nullptr;
}
static void vfs_close(vfs_node_t) {}
''' + code + r'''
int main()
{
    char path[256] = "/apps/builtin/texter.elf";
    assert(migrate_runfile_app(path, sizeof(path)));
    assert(!strcmp(path, "/apps/builtin/texter/texter.elf"));
    assert(!migrate_runfile_app(path, sizeof(path)));
    strcpy(path, "/apps/system/fmanager.elf");
    assert(migrate_runfile_app(path, sizeof(path)));
    strcpy(path, "/apps/thirdparty/custom.elf");
    assert(!migrate_runfile_app(path, sizeof(path)));
    assert(!strcmp(path, "/apps/thirdparty/custom.elf"));
    strcpy(path, "/users/test/custom.elf");
    assert(!migrate_runfile_app(path, sizeof(path)));
    for (const char *installed : {"/apps/xingji-pinyin/inmeth_pinyin.elf", "/apps/xingji-pinyin/settings.elf"})
    {
        strcpy(path, installed);
        assert(!migrate_runfile_app(path, sizeof(path)) && !strcmp(path, installed));
    }
    for (const char *legacy : {"/apps/system/inmeth_pinyin.elf", "/apps/system/inmeth_pinyin/inmeth_pinyin.elf",
                               "/apps/xingji-pinyin/inmeth_pinyin/inmeth_pinyin.elf"})
    {
        strcpy(path, legacy);
        assert(migrate_runfile_app(path, sizeof(path)) && !strcmp(path, "/apps/xingji-pinyin/inmeth_pinyin.elf"));
    }
    strcpy(path, "/apps/xingji-pinyin/settings/settings.elf");
    assert(migrate_runfile_app(path, sizeof(path)) && !strcmp(path, "/apps/xingji-pinyin/settings.elf"));
    memset(path, 'x', sizeof(path));
    assert(!migrate_runfile_app(path, sizeof(path)));
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-associations-") as temporary:
            temporary = Path(temporary)
            (temporary / "test.cpp").write_text(harness)
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-pie", "-no-pie", str(temporary / "test.cpp"), "-o", str(temporary / "test")],
                           check=True)
            subprocess.run([str(temporary / "test")], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    unittest.main()
