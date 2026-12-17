"""Exercise production ELF/EPF loading without borrowing the target CR3."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class ElfLoaderTests(unittest.TestCase):
    def test_explicit_target_pages_preemption_bss_interpreter_and_failed_mapping(self):
        source = (ROOT / "OpenXJ380/kernel/user/user.cpp").read_text()
        signatures = ("static void free_file_image(", "static int read_vfs_file(", "static int read_elf_file_range(",
                      "struct ElfVfsSource",
                      "static bool elf_range_in_file(", "static int find_elf_interpreter(",
                      "static bool zero_user_elf_range(", "static int load_user_elf_image(",
                      "uint64_t parse_elf_file(")
        with tempfile.TemporaryDirectory(prefix="xj380-elf-loader-") as directory:
            work = Path(directory)
            for filename in ("krlibc.h", "proto.hpp", "mm/lazyalloc.h", "mm/page.h"):
                path = work / filename
                path.parent.mkdir(exist_ok=True)
                path.write_text("#pragma once\n")
            (work / "mm/uaccess.h").write_text((ROOT / "OpenXJ380/include/mm/uaccess.h").read_text())
            (work / "epf.h").write_text((ROOT / "OpenXJ380/include/epf.h").read_text())
            (work / "epf_format.h").write_text((ROOT / "OpenXJ380/include/epf_format.h").read_text())
            (work / "elf_reader.h").write_text((ROOT / "OpenXJ380/include/user/elf_reader.h").read_text())
            epf = (ROOT / "OpenXJ380/kernel/user/epf.cpp").read_text()
            (work / "epf.production.inc").write_text("\n".join(
                line for line in epf.splitlines() if not line.startswith("#include")))
            structure = source[source.index("typedef struct loaded_user_elf"):
                               source.index("} loaded_user_elf_t;") + len("} loaded_user_elf_t;")]
            environment_abi = (ROOT / "OpenXJ380/kernel/user/environment_elf.cpp").read_text()
            environment_abi = "\n".join(line for line in environment_abi.splitlines()
                                          if not line.startswith("#include"))
            definitions = (function(source, item) + (";" if item.startswith("struct ") else "")
                           for item in signatures)
            (work / "production.inc").write_text('#include "elf_reader.h"\n' + environment_abi + "\n" + structure +
                                                "\n" + "\n\n".join(definitions))
            binary = work / "loader"
            command = ["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-conversion-null",
                       "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g", "-no-pie",
                       "-I", str(work),
                       str(ROOT / "tests/elf_loader_harness.cpp"), "-o", str(binary)]
            subprocess.run(command, check=True)
            environment = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1"}
            subprocess.run([str(binary)], check=True, timeout=30, env=environment)


if __name__ == "__main__":
    unittest.main()
