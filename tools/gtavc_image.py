# SPDX-License-Identifier: Apache-2.0
"""Build a private ext4 image from an external PC installation, without a game cache."""
from __future__ import annotations

from contextlib import ExitStack
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
STAGE_PARENT = Path("/var/tmp")

# The original audio streams include MP3 cutscenes and ambient sound. The separate
# mp3/ directory contains the player's own music and must never be imported.
EXTENSIONS = {
    "anim": {".ifp"},
    "audio": {".adf", ".mp3", ".raw", ".sdt", ".wav"},
    "data": {".cfg", ".col", ".dat", ".ide", ".ipl", ".sc", ".scm", ".zon"},
    "models": {".bmp", ".col", ".dff", ".txd"},
    "movies": {".mpg"},
    "skins": {".bmp"},
    "text": {".gxt"},
    "txd": {".txd"},
}
# Only these PC sound streams belong in Audio/. Skip unrecognized personal tracks.
AUDIO_MP3 = frozenset("""
    ambsil ass_1 ass_2 bank_1 bank_2a bank_2b bank_3a bank_3b bank_4 bclosed beachamb bike_1 bike_2 bike_3 bopen
    bud_1 bud_2 bud_3 cap_1 car_1 city cnt_1a cnt_1b cnt_2 cok_1 cok_2a cok_2b cok_3 cok_4a cok_4a2 cok_4b
    col_1 col_2 col_3a col_4a col_5a col_5b cub_1 cub_2 cub_3 cub_4 dirtring drug_1 fin fin2 finale fist glight
    hat_1 hat_2 hat_3 hbeach hcity hotel hwater ice_1 int_a int_b int_d int_m law_1a law_1b law_2a law_2b law_2c
    law_3 law_4 law4riot malibu mallamb miscom phil_1 phil_2 police porn_1 porn_2 porn_3 porn_4 resc_1a rok_1
    rok_2 rok_3a strip stripa tax_1 taxi tex_1 tex_2 tex_3 water
""".split())
SUBDIRECTORIES = {"data/maps", "data/paths", "models/coll", "models/generic"}
REQUIRED = {
    "anim/cuts.dir", "anim/cuts.img", "anim/ped.ifp",
    "audio/sfx.raw", "audio/sfx.sdt",
    "data/default.dat", "data/gta_vc.dat", "data/handling.cfg", "data/main.scm",
    "models/fonts.txd", "models/fronten1.txd", "models/gta3.dir", "models/gta3.img",
    "text/american.gxt", "txd/loadsc0.txd",
}


def external_path(name: str, path: Path) -> Path:
    if not path.is_absolute() or ".." in path.parts:
        raise ValueError(f"{name} must be an absolute path without '..'")
    # A linked checkout has a .git file, while the main checkout has a directory.
    # Check ancestors on disk so this also covers other repositories and DrvFS
    # aliases with different capitalization.
    for entry in (path, *path.parents):
        if entry.is_symlink():
            raise ValueError(f"{name} must not traverse symlinks")
        marker = entry / ".git"
        if entry == ROOT or marker.is_file() or marker.is_symlink() or (marker / "HEAD").is_file():
            raise ValueError(f"{name} must be outside all Git working trees")
    return path


def image_paths() -> tuple[Path, Path]:
    source = external_path("GTAVC_ROOT", Path(os.environ.get("GTAVC_ROOT", "")))
    image = external_path("GTAVC_IMAGE", Path(os.environ.get("GTAVC_IMAGE", "")))
    parent = external_path("staging directory", STAGE_PARENT)
    if not source.is_dir():
        raise ValueError("GTAVC_ROOT must be an existing game installation directory")
    # samefile also handles a case-insensitive host mount with mixed path spelling.
    ancestors = (image, *image.parents, parent, *parent.parents)
    if source.is_relative_to(image) or any(p.is_dir() and p.samefile(source) for p in ancestors):
        raise ValueError("GTAVC_ROOT must not overlap the output or staging directory")
    if image.suffix.lower() != ".img" or (image.exists() and (not image.is_file() or image.stat().st_nlink != 1)):
        raise ValueError("GTAVC_IMAGE must name a regular .img file without hard links")
    return source, image


def asset_plan(source: Path) -> dict[str, Path]:
    """Validate the full selection before writing any data to the temporary root."""
    files = {}

    def visit(directory: Path, relative: Path) -> None:
        names = set()
        for entry in directory.iterdir():
            name = entry.name.casefold()
            if name in names:
                raise ValueError(f"case-insensitive name collision in {relative}: {name}")
            names.add(name)
            if entry.is_symlink():
                raise ValueError(f"symlink in game installation: {relative / name}")
            target = relative / name
            category = target.parts[0]
            if category not in EXTENSIONS or name.startswith("."):
                continue
            if entry.is_dir():
                if (len(target.parts) == 1 or target.as_posix() in SUBDIRECTORIES or
                        target.parent == Path("data/maps")):
                    visit(entry, target)
            elif not entry.is_file():
                raise ValueError(f"unexpected special file in game installation: {target}")
            # Only the two original IMG/DIR pairs in REQUIRED are inputs.
            # models/txd.* and data/caps.dat are caches for a previous renderer.
            elif target.suffix in EXTENSIONS[category] or target.as_posix() in REQUIRED:
                if target.as_posix() == "data/caps.dat":
                    continue
                if target.suffix == ".mp3" and target.stem not in AUDIO_MP3:
                    continue
                files[target.as_posix()] = entry

    visit(source, Path())
    for name in sorted(REQUIRED):
        if name not in files or not files[name].stat().st_size:
            raise ValueError(f"missing or empty required Vice City asset: {name}")
    return files


def install_assets(root: Path, files: dict[str, Path]) -> Path:
    game = root / "opt/gtavc"
    external_path("guest game directory", game)
    game.mkdir(parents=True)
    (game / "skins").mkdir()
    with ExitStack() as handles:
        directories = {}

        def directory_fd(path: Path) -> int:
            # Staging the OS takes time. Re-open each source directory without
            # following any links inserted since the plan, then pin it for reuse.
            if path not in directories:
                parent = None if path == path.parent else directory_fd(path.parent)
                fd = os.open(path.name or path.anchor, os.O_DIRECTORY | os.O_NOFOLLOW | os.O_PATH, dir_fd=parent)
                handles.callback(os.close, fd)
                directories[path] = fd
            return directories[path]

        for name, source in files.items():
            target = game / name
            target.parent.mkdir(parents=True, exist_ok=True)
            flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK
            fd = os.open(source.name, flags, dir_fd=directory_fd(source.parent))
            with os.fdopen(fd, "rb") as reader, target.open("xb") as writer:
                if not stat.S_ISREG(os.fstat(fd).st_mode):
                    raise ValueError(f"expected a regular game asset: {name}")
                shutil.copyfileobj(reader, writer, length=1024 * 1024)
            # Never inherit DrvFS executable bits or change the host installation.
            target.chmod(0o644)
    return game


def build(stage_system, image_tool: Path) -> None:
    source, image = image_paths()
    files = asset_plan(source)
    if __package__:
        from . import gtavc_runtime
    else:
        import gtavc_runtime

    with tempfile.TemporaryDirectory(prefix="xj380-gtavc-", dir=STAGE_PARENT) as directory:
        root = Path(directory) / "root"
        stage_system(root, include_linux_compat=False, filesystem="ext4")
        game = install_assets(root, files)
        gtavc_runtime.stage(root, game)
        # Keep even an interrupted disk builder's scratch partitions inside
        # a private sibling of the output. Publish only a successful build.
        if image_paths() != (source, image):
            raise ValueError("game or image path changed during staging")
        image.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".xj380-gtavc-", dir=image.parent) as output:
            candidate = Path(output) / "disk.img"
            subprocess.run([sys.executable, str(image_tool), "--root", str(root), "--image", str(candidate),
                            "--fs", "ext4"], check=True, umask=0o077)
            if image_paths() != (source, image):
                raise ValueError("game or image path changed during packaging")
            os.replace(candidate, image)
    print(f"Created private Vice City image: {image}", flush=True)
