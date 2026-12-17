# SPDX-License-Identifier: Apache-2.0
"""Install the external reVC bundle and XJ380's verified Linux graphics runtime."""
from __future__ import annotations

import json
from pathlib import Path, PurePosixPath
import re

if __package__:
    from . import gtavc_deps, gtavc_engine, x11_glx_runtime, x11_runtime
    from .elf_runtime import validate_closure
    from .minecraft_client_profile import stage_audio
    from .terminal_runtime import digest, replace_file
else:
    import gtavc_deps
    import gtavc_engine
    import x11_glx_runtime
    import x11_runtime
    from elf_runtime import validate_closure
    from minecraft_client_profile import stage_audio
    from terminal_runtime import digest, replace_file

PROFILE = Path(__file__).resolve().parents[1] / "integration/gtavc"
GAME = "opt/gtavc"
LEGAL = "system/licenses/gtavc"


def locked_files() -> dict[str, str]:
    lock = gtavc_deps.load_lock()
    files = {"licenses/" + name: value for name, value in lock["common_licenses"].items()}
    files["licenses/" + gtavc_deps.LOCK.name] = digest(gtavc_deps.LOCK)
    for name, spec in lock["runtime"].items():
        files["lib/" + name] = spec["sha256"]
        files["licenses/" + spec["package"] + ".copyright"] = spec["copyright_sha256"]
    return files


def verified_bundle(cache: Path):
    current = cache / "current"
    if not current.is_file():
        raise ValueError("run tools/gtavc_engine.py fetch and build before packaging")
    key = current.read_text().strip()
    if not re.fullmatch("[0-9a-f]{64}", key):
        raise ValueError("invalid reVC bundle identifier")
    bundle = cache / "bundles" / key
    manifest = bundle / "manifest.json"
    if digest(manifest) != key:
        raise ValueError("reVC bundle manifest changed")
    data = json.loads(manifest.read_text())
    if data.get("revc") != gtavc_engine.REVC or data.get("librw") != gtavc_engine.LIBRW:
        raise ValueError("rebuild reVC with the pinned engine revisions")
    files = data["files"]
    locked = locked_files()
    if any(files.get(name) != checksum for name, checksum in locked.items()):
        raise ValueError("rebuild reVC with the locked runtime libraries and notices")
    required = {"gamefiles/gtavc.png", "licenses/Creative-Labs.txt", "reVC", "reVC.LICENSE", "librw.LICENSE",
                "gamefiles/TEXT/american.gxt", "gamefiles/models/generic.txd", *locked}
    if not required <= files.keys():
        raise ValueError("incomplete reVC bundle")
    for name, checksum in files.items():
        path = PurePosixPath(name)
        if (path.is_absolute() or ".." in path.parts or path.as_posix() != name or
                not (name in required or name.startswith(("gamefiles/", "licenses/"))) or
                (bundle / name).resolve() != bundle / name or digest(bundle / name) != checksum):
            raise ValueError(f"unsafe or modified reVC input: {name}")
    return bundle, files


def stage(root: Path, game: Path) -> None:
    if (root.resolve() == Path("/") or root.is_symlink() or game != root / GAME or not game.is_dir()
            or game.resolve() != root.resolve() / GAME):
        raise ValueError("expected a private guest staging root")
    bundle, files = verified_bundle(gtavc_engine.cache_dir())
    for runtime in (x11_runtime, x11_glx_runtime):
        runtime.stage(root, runtime.CACHE, runtime.load_lock())
    stage_audio(root, GAME)
    # Only replace the copies in the guest, never files in the host installation.
    destinations = set()
    for name in files:
        if name == "gamefiles/gtavc.png":
            target = "system/resources/icon/gtavc.png"
        elif name.startswith("gamefiles/"):
            target = GAME + "/" + name.removeprefix("gamefiles/").lower()
        elif name.startswith("licenses/") or name.endswith(".LICENSE"):
            target = LEGAL + "/" + name
        else:
            target = GAME + "/" + name
        if target in destinations:
            raise ValueError("conflicting reVC file: " + target)
        destinations.add(target)
        replace_file(root, target, (bundle / name).read_bytes(), 0o755 if name == "reVC" else 0o644)
    replace_file(root, LEGAL + "/manifest.json", (bundle / "manifest.json").read_bytes(), 0o644)
    replace_file(root, "usr/bin/gtavc", (PROFILE / "gtavc").read_bytes(), 0o755)
    replace_file(root, "apps/gtavc.desktop", (PROFILE / "gtavc.desktop").read_bytes(), 0o644)
    shortcut = {"Path": "/apps/gtavc.desktop", "Icon": "/system/resources/icon/gtavc.png"}
    replace_file(root, "system/resources/shortcuts/GTAVC.jlo", (json.dumps(shortcut) + "\n").encode(), 0o644)
    programs = ["/opt/gtavc/reVC", "/usr/bin/bash", "/opt/gtavc/xj380-audio/libxj380_oss.so",
                *x11_glx_runtime.ROOTS]
    closure = validate_closure(root, programs, ("/opt/gtavc/lib", "/usr/lib", "/lib", "/lib64"))
    if not all("/opt/gtavc/lib/" + name in closure for name in gtavc_engine.LIBS):
        raise ValueError("reVC did not resolve the selected game libraries")
    print(f"Verified Vice City desktop runtime ({len(closure)} ELF files)", flush=True)
