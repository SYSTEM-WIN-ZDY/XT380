# SPDX-License-Identifier: Apache-2.0
"""Shared Linux graphics dependencies and isolated, persistent local desktop images."""
from __future__ import annotations

import json
from pathlib import Path
import tempfile

try:
    from tools import linux_ime, terminal_runtime as terminal, vscode_graphics_runtime as graphics, x11_runtime as x11
except ModuleNotFoundError:
    import linux_ime
    import terminal_runtime as terminal
    import vscode_graphics_runtime as graphics
    import x11_runtime as x11

ROOT = Path(__file__).resolve().parents[1]
GRAPHICS_CACHE = ROOT / "out/vscode/cache"


def graphics_lock() -> dict:
    # Keep the terminal image's newer loader and glibc as one matched set.
    lock = graphics.load_lock()
    lock["packages"] = [p for p in lock["packages"] if p["name"] != "glibc"]
    lock["libraries"] = {k: v for k, v in lock["libraries"].items() if v["package"] != "glibc"}
    return lock


def fetch() -> None:
    terminal.fetch(terminal.cache_path(), terminal.load_lock())
    graphics.fetch_inputs(GRAPHICS_CACHE / "runtime", GRAPHICS_CACHE / "review", graphics_lock())
    x11.fetch(x11.CACHE, x11.load_lock())


def stage(root: Path, stage_app) -> dict:
    if root.is_symlink() or root.resolve() == Path("/") or not (root / terminal.MANIFEST).is_file():
        raise ValueError("expected an isolated XJ380 root with the terminal runtime installed")
    gl, xl = graphics_lock(), x11.load_lock()
    graphics.stage(root, GRAPHICS_CACHE / "runtime", GRAPHICS_CACHE / "review", gl)
    x11.stage(root, x11.CACHE, xl)
    result = stage_app(root)
    linux_ime.stage(root, GRAPHICS_CACHE / "runtime", gl)
    # Verify the final overlay, including loader aliases shared by all three runtimes.
    graphics.validate(root, gl)
    x11.verify(root, x11.CACHE, xl)
    terminal.validate(root, terminal.load_lock())
    return result


def ensure_image(product: str, image: Path, components: dict[str, str], stage_system, build_disk,
                 stage_desktop, inputs: tuple[Path, ...]) -> None:
    """Never rebuild over an existing disk, which may contain a user's profile."""
    if image.is_symlink() or image.resolve() == (ROOT / "XJ380.img").resolve():
        raise ValueError(f"refusing to use this path for a local {product} image: {image}")
    image = image.resolve()
    name = product.lower()
    metadata = image.with_name(f"{image.name}.{name}.json")
    inputs = (*inputs, terminal.LOCK, graphics.LOCK, x11.LOCK, Path(__file__), *linux_ime.INPUTS)
    identity = {"schema": 1, "image_type": f"local-{name}-acceptance", "release_image_inclusion": False,
                "components": components, "inputs": {path.name: terminal.digest(path) for path in inputs}}
    image.parent.mkdir(parents=True, exist_ok=True)
    guard = image.with_name(image.name + ".package.lock")
    with guard.open("x"):
        try:
            if metadata.is_symlink():
                raise ValueError(f"refusing a symlink for {product} image metadata")
            if image.exists() or metadata.exists():
                if (not image.is_file() or not metadata.is_file()
                        or json.loads(metadata.read_text()) != identity):
                    raise ValueError(f"unmanaged or outdated image {image}, choose a new {name.upper()}_IMAGE path")
                print(f"Reusing local {product} image: {image}")
                return
            with tempfile.TemporaryDirectory(prefix=f"xj380-{name}-") as folder:
                root = Path(folder) / "root"
                stage_system(root, include_linux_compat=False, filesystem="ext4")
                print(product, stage_desktop(root), flush=True)
                build_disk(root, image)
            with metadata.open("x") as output:
                json.dump(identity, output, indent=2)
                output.write("\n")
        finally:
            guard.unlink()
