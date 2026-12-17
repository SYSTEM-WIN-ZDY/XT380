"""Exercise real font ownership, versioned syscalls and layout under sanitizers."""
from pathlib import Path
import hashlib
import json
import os
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class FontApiTests(unittest.TestCase):
    def test_catalog_matches_supplied_assets(self):
        catalog = json.loads((ROOT / "font/ttf/FONTS.json").read_text())
        header = (ROOT / "font/ttf/font_catalog.h").read_text()
        header_hashes = bytes(int(value, 16) for value in re.findall(r"0x[0-9a-f]{2}", header))
        for index, entry in enumerate(catalog["fonts"]):
            data = (ROOT / "font/ttf" / entry["file"]).read_bytes()
            self.assertEqual(len(data), entry["bytes"])
            self.assertEqual(hashlib.sha256(data).hexdigest(), entry["sha256"])
            self.assertIn('"' + entry["file"] + '"', header)
            digest = bytes.fromhex(entry["sha256"])
            self.assertEqual(header_hashes[index * 32:(index + 1) * 32], digest)
            self.assertTrue((ROOT / "resources/licenses/fonts" / (entry["file"] + ".txt")).is_file())

    def test_real_manager_and_user_boundary(self):
        with tempfile.TemporaryDirectory(prefix="xj380-font-api-") as directory:
            work = Path(directory)

            def stub(name, text):
                target = work / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(text)

            stub("proto.hpp", "#pragma once\n#include <cstdlib>\n#include <cstring>\n"
                 "using Rune=int;\nint chartorune(Rune*,const char*);\n")
            stub("krlibc.h", "#pragma once\n#include <proto.hpp>\n")
            stub("math.hpp", "#pragma once\n#include <cmath>\n")
            stub("cpu/lock.h", "#pragma once\n#include <cassert>\n#include <mutex>\n"
                 "extern thread_local unsigned spin_depth;\nusing spin_t=std::mutex;\n#define SPIN_INIT {}\n"
                 "inline void spin_lock(spin_t*p){p->lock();++spin_depth;}\n"
                 "inline void spin_unlock(spin_t*p){--spin_depth;p->unlock();}\n")
            stub("task/pcb.h", "#pragma once\nstruct process_control_block {void *pagedir;};\n"
                 "using pcb_t=process_control_block*;\nstruct thread_control_block {pcb_t parent_group;};\n"
                 "using tcb_t=thread_control_block*;\ntcb_t get_current_task();\n")
            stub("task/scheduler.h", "#pragma once\nbool scheduler_is_enabled();\n")
            stub("fs/vfs/vfs.h", "#pragma once\n#include <cstddef>\n#include <cstdint>\n"
                 "struct vfs_node {};\nusing vfs_node_t=vfs_node*;\n")
            stub("syscall/xapi_user.h", "#pragma once\n#include <cstddef>\n"
                 "bool copy_from_user_pagedir(void*,void*,const void*,size_t);\n"
                 "bool copy_to_user_pagedir(void*,void*,const void*,size_t);\n"
                 "bool user_range_mapped(void*,void*,size_t);\n")
            for name in ("xtext.h", "ttf_font.h"):
                stub(name, (ROOT / "include" / name).read_text())
            api = (ROOT / "include/ttf.h").read_text().split("// Reference bounds", 1)[1].split("// font/ttf/", 1)[0]
            stub("ttf.h", "#pragma once\n#include <xtext.h>\n#include <ttf_font.h>\n"
                 "struct SHEET_BUFFER{unsigned char r,g,b,a;};\n"
                 "struct SHEET{void*buffer;unsigned width,height;};\n// Reference bounds" + api)
            source = (ROOT / "kernel/syscall/xapi/xgui.cpp").read_text()
            handler = source[source.index("int64_t do_xapi_TextLayout("):
                             source.index("static int xapi_draw_legacy_text(")]
            stub("font_syscall.inc", handler)
            binary = work / "font-api"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-pthread",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/font_api_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary), *[str(ROOT / "font/ttf" / name) for name in
                            ("XJ380F.ttf", "XJ380C.ttf", "XJ380L.ttf", "XJ380B.ttf")]],
                           check=True, timeout=120, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1"})


if __name__ == "__main__":
    unittest.main()
