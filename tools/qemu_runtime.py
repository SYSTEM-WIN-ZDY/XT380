"""Prepare a private Linux QEMU for a local XJ380 test image.

The input is an installed Ubuntu amd64 QEMU. No guest program runs during
staging. The caller supplies LD_LIBRARY_PATH=/apps/qemu/lib and
-L /apps/qemu/share to the child process. For Xwayland, additionally use
QEMU_MODULE_DIR=/apps/qemu/modules, SDL_VIDEODRIVER=x11, SDL_RENDER_DRIVER=software
and -display sdl,gl=off. Keep this out of product images.
"""
from __future__ import annotations

import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from tools import terminal_runtime
from tools.build_guard import require_unlocked
from tools.elf_runtime import Elf, GuestRoot, validate_closure

ROOT = Path(__file__).resolve().parents[1]
HOST_BINARY = Path("/usr/bin/qemu-system-x86_64")
HOME = "apps/qemu"
BINARY = f"/{HOME}/{HOST_BINARY.name}"
LIBRARY_PATH = f"/{HOME}/lib"
MODULE_DIR = f"/{HOME}/modules"
# ui-sdl references symbols exported by ui-opengl even with gl=off. The
# loader uses QEMU module metadata, so DT_NEEDED alone misses this dependency.
GUI_MODULES = tuple(Path("/usr/lib/x86_64-linux-gnu/qemu") / name for name in ("ui-sdl.so", "ui-opengl.so"))
MANIFEST = HOME + "/MANIFEST.json"
DATA = (
    *(Path("/usr/share/seabios") / name for name in
      ("bios.bin", "bios-256k.bin", "vgabios-stdvga.bin", "vgabios-isavga.bin")),
    *(Path("/usr/share/qemu") / name for name in
      ("kvmvapic.bin", "linuxboot.bin", "linuxboot_dma.bin", "multiboot.bin", "pvh.bin")),
)


def package_info(paths: list[Path]) -> tuple[dict[Path, str], dict[str, dict]]:
    """Record exact local package owners without executing binaries or maintainer scripts."""
    owners = {}
    lines = subprocess.check_output(["dpkg-query", "-S", "--", *paths], text=True)
    for line in lines.splitlines():
        package, path = line.split(": ", 1)
        owners[Path(path)] = package
    names = sorted(set(owners.values()))
    fmt = "${binary:Package}\t${Version}\t${source:Package}\t${source:Version}\n"
    lines = subprocess.check_output(["dpkg-query", "-W", "-f=" + fmt, "--", *names], text=True)
    packages = {}
    for line in lines.splitlines():
        name, version, source, revision = line.split("\t")
        packages[name] = {"version": version, "source": source, "source_version": revision}
    return owners, packages


def check_module_abi(executable: Path, modules: tuple[Path, ...]) -> None:
    # QEMU checks a build-specific exported stamp before loading any module.
    stamp = re.search(rb"qemu_stamp_[0-9a-f]+\x00", executable.read_bytes())
    if not stamp or any(stamp.group() not in module.read_bytes() for module in modules):
        raise ValueError("QEMU GUI modules do not match the executable's build stamp")


def inputs(*, gui: bool = False) -> tuple[dict[str, Path], dict]:
    # Resolve SONAMEs from installed ELF files. Only the image supplies glibc,
    # including its interpreter, so a host upgrade cannot replace the guest ABI.
    modules = GUI_MODULES if gui else ()
    if modules:
        check_module_abi(HOST_BINARY, modules)
    programs = [str(HOST_BINARY), *(str(module) for module in modules)]
    closure = validate_closure(Path("/"), programs, ("/usr/lib/x86_64-linux-gnu", "/usr/lib"))
    objects = [Path(name) for name in closure]
    owners, packages = package_info([*objects, *DATA])
    sources = {HOST_BINARY.name: HOST_BINARY, **{"share/" + path.name: path for path in DATA}}
    sources.update({"modules/" + module.name: module for module in modules})
    for path in objects:
        if path == HOST_BINARY or path in modules or packages[owners[path]]["source"] == "glibc":
            continue
        binary = Elf.read(path)
        if (not binary or not binary.soname or binary.soname == ".."
                or Path(binary.soname).name != binary.soname):
            raise ValueError(f"unsafe or missing library SONAME: {path}")
        key = "lib/" + binary.soname
        if key in sources:
            raise ValueError(f"conflicting QEMU dependency: {key}")
        sources[key] = path
    packages = {name: packages[name] for name in sorted({owners[path] for path in sources.values()})}
    for name in packages:
        package = name.split(":")[0]
        sources[f"licenses/{package}.copyright"] = Path("/usr/share/doc") / package / "copyright"
    for name in ("GPL-2", "GPL-3", "LGPL-2", "LGPL-2.1", "LGPL-3"):
        sources["licenses/" + name] = Path("/usr/share/common-licenses") / name
    sources["OVMF.fd"] = ROOT / "OVMF.fd"
    manifest = {
        "schema": 1, "local_test_only": True, "gui": gui, "packages": packages,
        "origin": {key: {"source": str(path) if key != "OVMF.fd" else "project:OVMF.fd",
                         "package": owners.get(path)} for key, path in sources.items()},
    }
    return sources, manifest


def stage(root: Path, *, gui: bool = False) -> dict:
    """Populate a fresh test image without writing into shared guest library directories."""
    require_unlocked(ROOT)
    apps = terminal_runtime.make_directory(root, "apps")
    destination = root / HOME
    if destination.exists() or destination.is_symlink():
        raise FileExistsError(f"QEMU staging needs a fresh destination: {destination}")
    sources, manifest = inputs(gui=gui)
    with tempfile.TemporaryDirectory(dir=apps, prefix=".qemu-") as temporary:
        work = Path(temporary)
        files = {}
        for name, source in sources.items():
            target = work / name
            target.parent.mkdir(exist_ok=True)
            shutil.copyfile(source, target)
            target.chmod(0o755 if source == HOST_BINARY else 0o644)
            files[name] = terminal_runtime.digest(target)
        manifest["sha256"] = files
        (work / "MANIFEST.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        work.chmod(0o755)
        work.rename(destination)
    return manifest


def validate(root: Path, *, gui: bool | None = None) -> dict:
    """Verify the image alone, including transitive ELF version requirements."""
    guest = GuestRoot(root)
    resolved, manifest_path = guest.resolve(MANIFEST)
    if resolved != "/" + MANIFEST:
        raise ValueError("redirected QEMU manifest")
    manifest = json.loads(manifest_path.read_text())
    files = manifest["sha256"]
    has_gui = manifest.get("gui", False)
    if type(has_gui) is not bool or (gui is not None and gui != has_gui):
        raise ValueError("QEMU display profile mismatch")
    required = {HOST_BINARY.name, "OVMF.fd", *("share/" + path.name for path in DATA)}
    modules = tuple("modules/" + path.name for path in GUI_MODULES) if has_gui else ()
    required.update(modules)
    if (manifest.get("schema") != 1 or manifest.get("local_test_only") is not True
            or not required.issubset(files) or set(manifest["origin"]) != set(files)):
        raise ValueError("incomplete QEMU test manifest")
    for name, expected in files.items():
        target = f"/{HOME}/{name}"
        resolved, path = guest.resolve(target)
        if resolved != target or not path.is_file() or terminal_runtime.digest(path) != expected:
            raise ValueError(f"QEMU content mismatch: {name}")
    # The private directory precedes glibc's defaults. An unexpected SONAME
    # could otherwise shadow even a verified library in the base image.
    for directory in (LIBRARY_PATH, MODULE_DIR):
        path = root / directory.lstrip("/")
        if directory == MODULE_DIR and not modules and not path.exists() and not path.is_symlink():
            continue
        if path.is_symlink():
            raise ValueError(f"redirected QEMU directory: {directory}")
        for entry in path.iterdir():
            if entry.relative_to(root / HOME).as_posix() not in files:
                raise ValueError(f"unlisted QEMU library: {entry.name}")
    defaults = terminal_runtime.library_search(terminal_runtime.load_lock())
    programs = [BINARY, *(f"/{HOME}/{name}" for name in modules)]
    closure = validate_closure(root, programs, (LIBRARY_PATH, *defaults))
    package = manifest["origin"][HOST_BINARY.name]["package"]
    return {"objects": len(closure), "sha256": files[HOST_BINARY.name],
            "version": manifest["packages"][package]["version"]}
