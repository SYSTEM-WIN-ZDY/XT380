#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fetch or stage the opt-in Minecraft 1.20.4 native desktop profile."""
from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import tempfile

try:
    from tools import lwjgl_runtime, minecraft_client_runtime, minecraft_system_runtime, x11_glx_runtime, x11_runtime
    from tools.build_guard import require_unlocked
    from tools.elf_runtime import GuestRoot, validate_closure
    from tools.terminal_runtime import replace_file
except ModuleNotFoundError:
    import lwjgl_runtime
    import minecraft_client_runtime
    import minecraft_system_runtime
    import x11_glx_runtime
    import x11_runtime
    from build_guard import require_unlocked
    from elf_runtime import GuestRoot, validate_closure
    from terminal_runtime import replace_file


ROOT = Path(__file__).resolve().parents[1]
AUDIO_SOURCE = ROOT / "integration/mesa-minecraft-virgl/audio"


def fetch() -> None:
    for runtime in (x11_runtime, x11_glx_runtime, lwjgl_runtime, minecraft_system_runtime, minecraft_client_runtime):
        print(f"Preparing {runtime.__name__.rsplit('.', 1)[-1]}", flush=True)
        runtime.fetch(runtime.CACHE, runtime.load_lock())


def stage_audio(root: Path, client_home: str) -> None:
    """Build the first-party OpenAL OSS adapter and check it against guest glibc."""
    profile = f"{client_home}/xj380-audio"
    library = f"{profile}/libxj380_oss.so"
    with tempfile.TemporaryDirectory(prefix="minecraft-xaudio-") as temporary:
        output = Path(temporary) / "libxj380_oss.so"
        subprocess.run(["clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-fPIC", "-shared", "-pthread",
                        "-idirafter", str(ROOT / "include"), "-Wl,--no-undefined", "-Wl,-soname,libxj380_oss.so",
                        "-o", str(output), str(AUDIO_SOURCE / "oss_xaudio.c"), "-ldl"], check=True)
        replace_file(root, library, output.read_bytes(), 0o644)
    validate_closure(root, ["/" + library], ("/usr/lib", "/lib", "/lib64"))
    replace_file(root, f"{profile}/alsoft.conf", (AUDIO_SOURCE / "alsoft.conf").read_bytes(), 0o644)


def stage(root: Path) -> None:
    if root.is_symlink() or root.resolve() == Path("/"):
        raise ValueError("Minecraft requires an owned guest staging root")
    if not GuestRoot(root).resolve("/usr/bin/java17")[1].stat().st_mode & 0o111:
        raise ValueError("Minecraft needs an executable Java 17 launcher in the staging root")
    for runtime in (x11_runtime, x11_glx_runtime, lwjgl_runtime, minecraft_system_runtime):
        print(f"Staging {runtime.__name__.rsplit('.', 1)[-1]}", flush=True)
        runtime.stage(root, runtime.CACHE, runtime.load_lock())
    client = minecraft_client_runtime
    lock = client.load_lock()
    stage_audio(root, lock["home"])
    client.stage(root, client.CACHE, lock)
    record = client.verify(root, client.CACHE, lock)
    print(f"Verified Minecraft {record['version']}: {len(record['files'])} original files", flush=True)


def main() -> None:
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("fetch")
    commands.add_parser("stage").add_argument("root", type=Path)
    args = parser.parse_args()
    if args.command == "fetch":
        fetch()
    else:
        stage(args.root)


if __name__ == "__main__":
    main()
