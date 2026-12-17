# SPDX-License-Identifier: Apache-2.0
"""Stage the seven X11 extension DSOs loaded by Wine on the SHM Xwayland image."""
from __future__ import annotations

import hashlib
import json
from pathlib import Path

try:
    from tools import terminal_runtime as terminal, x11_glx_runtime as glx, x11_runtime as x11
    from tools.elf_runtime import Elf, validate_closure
except ModuleNotFoundError:
    import terminal_runtime as terminal
    import x11_glx_runtime as glx
    import x11_runtime as x11
    from elf_runtime import Elf, validate_closure

LOCK = glx.LOCK
LEGAL = "system/licenses/wine-acceptance/x11/"
SONAMES = ("libXrender.so.1", "libXfixes.so.3", "libXcursor.so.1", "libXi.so.6",
           "libXrandr.so.2", "libXinerama.so.1", "libXxf86vm.so.1")


def _selection() -> dict:
    lock = glx.load_lock(LOCK)
    if glx.digest(x11.LOCK) != lock["base_x11_lock_sha256"]:
        raise ValueError("Wine X11 libraries require the reviewed Xwayland base lock")
    files = {}
    for soname in SONAMES:
        name = "usr/lib/" + soname
        spec = lock["files"].get(name, {})
        if spec.get("soname") != soname or spec.get("package") != soname.split(".so.")[0]:
            raise ValueError("unexpected Wine X11 library identity: " + name)
        files[name] = spec
    names = {spec["package"] for spec in files.values()}
    packages = [p for p in lock["packages"] if p["name"] in names]
    required = {notice for package in packages for notice in package["required_notices"]}
    reviews = [review for review in lock["source_reviews"]
               if any("upstream/" + item["destination"] in required for item in review["notices"])]
    notices = {"upstream/" + item["destination"] for review in reviews for item in review["notices"]}
    if notices != required or any(p["license_choice"] != "MIT" for p in packages):
        raise ValueError("Wine X11 license inputs changed")
    return {"files": files, "packages": packages, "source_reviews": reviews,
            "package_notices": {}, "standalone_notices": []}


def fetch() -> None:
    glx.fetch(glx.CACHE, _selection())


def stage(root: Path) -> dict:
    if root.is_symlink() or root.resolve() == Path("/"):
        raise ValueError("Wine X11 libraries require an isolated staging root")
    selected = _selection()
    # The SHM extractor verifies archive, member and upstream notice hashes.
    # Keep the full GLX overlay's Mesa libraries and driver aliases out.
    payload = x11.payload(glx.CACHE, selected)
    for name, spec in selected["files"].items():
        binary = Elf(payload[name])
        if len(payload[name]) != spec["size"] or binary.soname != spec["soname"] or binary.needed != spec["needed"]:
            raise ValueError("Wine X11 ELF metadata mismatch: " + name)
    files = {name.replace("system/licenses/x11/", LEGAL): data for name, data in payload.items()}
    hashes = {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}
    for name, digest in hashes.items():
        path = root / name
        terminal.make_directory(root, str(Path(name).parent))
        if path.is_symlink() or (path.exists() and glx.digest(path) != digest):
            raise ValueError("conflicting Wine X11 file: " + name)
    for name, data in files.items():
        terminal.replace_file(root, name, data, 0o755 if name in selected["files"] else 0o644)

    # libXext comes from the Wine runtime's Debian multiarch directory.
    closure = validate_closure(root, ["/" + name for name in selected["files"]],
                               terminal.library_search(terminal.load_lock()))
    manifest = {"schema": 1, "lock_sha256": glx.digest(LOCK), "packages": selected["packages"],
                "source_reviews": selected["source_reviews"], "files": hashes, "closure": closure}
    data = (json.dumps(manifest, indent=2) + "\n").encode()
    terminal.replace_file(root, LEGAL + "MANIFEST.json", data, 0o644)
    return {"libraries": len(SONAMES), "files": len(files), "elf_objects": len(closure),
            "sha256": hashlib.sha256(data).hexdigest()}
