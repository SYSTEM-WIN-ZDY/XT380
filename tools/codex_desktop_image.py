#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build an isolated ext4 QEMU image with the pinned OpenAI desktop preview."""

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

try:
    from tools import ninja_build, terminal_runtime, vscode_graphics_runtime, x11_runtime
    from tools.elf_runtime import GuestRoot, validate_closure
    from tools.terminal_runtime import digest
except ModuleNotFoundError:
    import ninja_build
    import terminal_runtime
    import vscode_graphics_runtime
    import x11_runtime
    from elf_runtime import GuestRoot, validate_closure
    from terminal_runtime import digest

LOCK = Path(__file__).with_suffix(".lock.json")
PROGRAMS = [
    "/usr/lib/chatgpt/ChatGPT",
    "/usr/lib/chatgpt/browser_crashpad_handler",
    "/usr/lib/chatgpt/resources/codex",
    "/usr/bin/Xwayland",
    "/usr/bin/xkbcomp",
    # Chromium opens this bridge with dlopen, so DT_NEEDED traversal alone
    # would not catch an image that omits it.
    "/usr/lib/libX11-xcb.so.1",
    "/bin/sh",
    "/usr/bin/readlink",
    "/usr/bin/dirname",
]


def verify_package(package: Path) -> dict:
    lock = json.loads(LOCK.read_text())
    if digest(package) != lock["sha256"]:
        raise ValueError("official desktop package does not match the pinned SHA-256")
    fields = subprocess.check_output([
        "dpkg-deb", "--field", str(package), "Package", "Version", "Architecture",
    ], text=True)
    metadata = dict(line.split(": ", 1) for line in fields.splitlines())
    for name in ("Package", "Version", "Architecture"):
        if metadata.get(name) != lock[name.lower()]:
            raise ValueError("official desktop package metadata does not match the lock: " + name)
    return lock


def build(package: Path, graphics_cache: Path, artifacts: Path, x11_cache: Path) -> None:
    ninja_build.require_unlocked(ninja_build.ROOT)
    lock = verify_package(package)
    graphics_lock = vscode_graphics_runtime.load_lock()
    terminal_lock = terminal_runtime.load_lock()
    defaults = terminal_runtime.library_search(terminal_lock)
    x11_lock = x11_runtime.load_lock()
    # Use one glibc and preserve its multiarch aliases. The VS Code fixture
    # lock contains an older copy of glibc; the other graphics DSOs are shared.
    graphics_lock["packages"] = [item for item in graphics_lock["packages"] if item["name"] != "glibc"]
    graphics_lock["libraries"] = {name: item for name, item in graphics_lock["libraries"].items()
                                  if item["package"] != "glibc"}
    artifacts.mkdir(parents=True, exist_ok=False)
    image = artifacts / "XJ380-codex-desktop.img"

    with tempfile.TemporaryDirectory(prefix="xj380-codex-desktop-") as temporary:
        root = Path(temporary) / "root"
        ninja_build.stage_full_system(root, include_linux_compat=False, filesystem="ext4")
        vscode_graphics_runtime.stage(root, graphics_cache / "runtime", graphics_cache / "review", graphics_lock)
        x11 = x11_runtime.stage(root, x11_cache, x11_lock)
        # Verify the merged root so a conflicting overlay cannot silently
        # replace a locked library, loader, or alias.
        graphics = vscode_graphics_runtime.validate(root, graphics_lock)
        x11_runtime.verify(root, x11_cache, x11_lock)
        terminal_runtime.validate(root, terminal_lock)

        # Extract files and notices from the pinned archive without executing Debian maintainer scripts.
        subprocess.run(["dpkg-deb", "--extract", str(package), str(root)], check=True)
        for command in ("readlink", "dirname"):
            (root / "usr/bin" / command).symlink_to("../../apps/busybox/busybox")

        guest = GuestRoot(root)
        launcher = guest.resolve("/usr/bin/chatgpt")[1]
        if launcher != root / "usr/lib/chatgpt/codex-launcher":
            raise ValueError("official desktop launcher link did not resolve to the packaged script")
        closure = validate_closure(root, PROGRAMS, defaults)
        key_files = PROGRAMS + [
            "/usr/bin/chatgpt",
            "/usr/share/applications/chatgpt.desktop",
            "/apps/system/elfrun/elfrun.elf",
            "/apps/system/linux-gui/linux-gui.elf",
            "/apps/system/wayland/wayland.elf",
            "/apps/system/x11/x11.elf",
            "/system/mod/graphics.sys",
            "/system/kernel.krl",
        ]
        manifest = {
            "package": lock,
            "files": {name: digest(guest.resolve(name)[1]) for name in key_files},
            "library_search": defaults,
            "elf_closure": closure,
            "graphics_runtime": graphics,
            "x11_runtime": {"profile": x11["profile"], "lock_sha256": x11["lock_sha256"]},
        }
        manifest_text = json.dumps(manifest, indent=2) + "\n"
        manifest_path = root / "system/licenses/codex-desktop/MANIFEST.json"
        manifest_path.parent.mkdir(parents=True)
        manifest_path.write_text(manifest_text)
        subprocess.run([
            sys.executable, str(ninja_build.provider_path("tools/make_disk_image.py")),
            "--root", str(root), "--image", str(image), "--fs", "ext4", "--esp-mib", "64",
        ], check=True)
    (artifacts / "manifest.json").write_text(manifest_text)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", type=Path, required=True, help="the pinned official amd64 .deb")
    parser.add_argument("--graphics-cache", type=Path, required=True, help="the existing reviewed Linux graphics cache")
    parser.add_argument("--artifacts", type=Path, required=True, help="a new directory for the image and manifest")
    parser.add_argument("--x11-cache", type=Path, default=x11_runtime.ROOT / "Bf/x11-cache",
                        help="cache of reviewed rootless Xwayland runtime packages (default: Bf/x11-cache)")
    args = parser.parse_args()
    try:
        build(args.package.resolve(), args.graphics_cache.resolve(), args.artifacts.resolve(), args.x11_cache.resolve())
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Codex desktop image build failed: {error}\n")


if __name__ == "__main__":
    main()
