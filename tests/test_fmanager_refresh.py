"""Run fmanager's real path, paint and event code against host API adapters."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from i18n_test_support import prepare_i18n

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class FmanagerRefreshTests(unittest.TestCase):
    def test_event_order_cache_invalidation_paths_and_rename(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-fmanager-test-") as directory:
            tmp = Path(directory)
            prepare_i18n(tmp)
            for name in ("x3api.h", "krlibc.h", "xguiapi.h", "libsys.h", "user/settings.h",
                         "xj380_i18n.h", "xposix/stdlib.h"):
                path = tmp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("#pragma once\n")
            (tmp / "xposix/errno.h").write_text("#pragma once\n#include <cerrno>\n")
            (tmp / "xmount.h").write_text((ROOT / "user/xapi/include/xmount.h").read_text())
            (tmp / "xshortcut.h").write_text((ROOT / "user/xapi/include/xshortcut.h").read_text())
            main = (ROOT / "user/fmanager/fmanager.cpp").read_text()
            selected = [
                "UINT64 fm_double_click_timeout_ns()", "static void load_preferences()",
                "static void fm_set_initial_path(",
                "char *fm_tr(", "void fm_refresh_context_menu()", "void fmanager_MessagePrcor(",
                "static void process_event(", "static const char *fm_error_text(INT64 ret)\n{",
                "static void fm_launch_file(",
                "static void fm_process_pending_events()", "static bool fm_copy_string(",
                "static bool fm_append_string(", "static bool fm_join_path_checked(",
                "static bool fm_make_selected_path(", "bool fm_selected_path(",
                "static int fm_save_desktop_shortcut(", "static void fm_create_shortcut()",
                "static void fm_open_shortcut_properties(", "static bool fm_draw_modal_base(",
                "static void fm_wait_modal()", "void fm_show_properties()",
                "void fm_cancel_inline_rename()", "static bool fm_select_file_by_name(",
                "static bool fm_start_inline_rename(", "static void fm_rename_selected()",
                "static void fm_new_folder()",
                "static bool fm_name_is_valid(", "void fm_finish_inline_rename()",
            ]
            (tmp / "fmanager_functions.inc").write_text("\n\n".join(function(main, name) for name in selected))
            binary = tmp / "fmanager-test"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-parameter", "-Wno-write-strings", "-pthread",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-include", str(tmp / "host_i18n.h"), "-I", str(tmp), "-I", str(ROOT / "user/include"), str(ROOT / "tests/fmanager_refresh_harness.cpp"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=60,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
