#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage Minecraft 1.20.4's unchanged, pinned Linux LWJGL graphics modules."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request
import zipfile

try:
    from tools import x11_glx_runtime as glx
    from tools.build_guard import require_unlocked
    from tools.elf_runtime import Elf, GuestRoot, validate_closure
    from tools.terminal_runtime import package_command, replace_file
    from tools.vscode_graphics_runtime import reviewed_notices
except ModuleNotFoundError:
    import x11_glx_runtime as glx
    from build_guard import require_unlocked
    from elf_runtime import Elf, GuestRoot, validate_closure
    from terminal_runtime import package_command, replace_file
    from vscode_graphics_runtime import reviewed_notices

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "tools/lwjgl_runtime.lock.json"
CACHE = Path(os.environ.get("BF_DIR", ROOT / "Bf")) / "lwjgl-cache"
PROFILE = "minecraft-1.20.4-lwjgl"
LEGAL = "system/licenses/lwjgl/"
MANIFEST = LEGAL + "MANIFEST.json"
LIBRARY = "usr/lib/lwjgl/3.3.2/"
JARS = "usr/share/java/lwjgl/3.3.2/"
MODULES = ("lwjgl", "lwjgl-glfw", "lwjgl-opengl")
NATIVES = ("libglfw.so", "liblwjgl_opengl.so", "liblwjgl.so")
ROOTS = ["/" + LIBRARY + name for name in NATIVES]
WAYLAND_LIBRARIES = ("libwayland-cursor.so.0", "libxkbcommon.so.0")
WAYLAND_ROOTS = ["/usr/lib/" + name for name in (*WAYLAND_LIBRARIES, "libwayland-client.so.0",
                                                "libwayland-egl.so.1", "libEGL.so.1")]
LOCALE_DIR = "usr/share/X11/locale/"
NOTICES = {
    "upstream/lwjgl3-3.3.2/LICENSE.md",
    "upstream/lwjgl3-3.3.2/modules/lwjgl/core/libffi_license.txt",
    "upstream/lwjgl3-3.3.2/modules/lwjgl/core/liburing_license.txt",
    "upstream/lwjgl3-3.3.2/modules/lwjgl/opengl/khronos_license.txt",
    "upstream/glfw-9a87635686c7fcb63ca63149c5b179b85a53a725/LICENSE.md",
}


def inputs(lock):
    return [lock["metadata"], *lock["artifacts"], *lock["source_reviews"], lock["wayland"]["xkbcommon"]]


def validate_lock(lock):
    if (lock.get("schema") != 1 or lock.get("profile") != PROFILE or lock.get("architecture") != "x86_64" or
            lock.get("version") != "3.3.2" or lock.get("minecraft_version") != "1.20.4" or
            lock.get("roots") != ROOTS):
        raise ValueError("unsupported LWJGL runtime profile")
    glx.checksum(lock.get("base_glx_lock_sha256"))
    for item in inputs(lock):
        if glx.x11_runtime.safe(item["archive"]) != PurePosixPath(item["archive"]).name:
            raise ValueError("invalid LWJGL input name")
        glx.checksum(item["sha256"])
    coordinates = {f"org.lwjgl:{module}:3.3.2{suffix}" for module in MODULES for suffix in ("", ":natives-linux")}
    if len(lock["artifacts"]) != 6 or {a["coordinate"] for a in lock["artifacts"]} != coordinates:
        raise ValueError("incomplete LWJGL graphics artifact set")
    archives = {a["archive"] for a in lock["artifacts"]}
    expected = {JARS + name for name in archives} | {LIBRARY + name for name in NATIVES}
    if set(lock["files"]) != expected:
        raise ValueError("invalid LWJGL selected files")
    for name, spec in lock["files"].items():
        if spec["archive"] not in archives or not 0 < spec["size"] <= 16 * 1024 * 1024:
            raise ValueError("invalid LWJGL file identity")
        glx.checksum(spec["sha256"])
        if name.startswith(LIBRARY):
            member = glx.x11_runtime.safe(spec["member"])
            if not member.startswith("linux/x64/org/lwjgl/") or not member.endswith("/" + PurePosixPath(name).name):
                raise ValueError("invalid LWJGL native member")
    actual = {"upstream/" + n["destination"] for s in lock["source_reviews"] for n in s["notices"]}
    if actual != NOTICES or set(lock.get("required_notices", [])) != NOTICES:
        raise ValueError("incomplete LWJGL upstream notices")
    if lock.get("license_choices") != {"lwjgl": "BSD-3-Clause", "glfw": "Zlib", "libffi": "MIT",
                                        "liburing": "MIT", "khronos_headers": "MIT"}:
        raise ValueError("unreviewed LWJGL license choices")
    wayland = lock["wayland"]
    xkbcommon = wayland["xkbcommon"]
    if (xkbcommon["name"] != "libxkbcommon" or xkbcommon["license_choice"] != "MIT" or
            not xkbcommon["source_revision"] or
            xkbcommon["url"] != "https://repo-default.voidlinux.org/current/" + xkbcommon["archive"] or
            set(wayland["libraries"]) != set(WAYLAND_LIBRARIES)):
        raise ValueError("unreviewed LWJGL Wayland dependencies")
    for spec in (*wayland["libraries"].values(), wayland["notice"]):
        glx.x11_runtime.safe(spec["member"])
        glx.checksum(spec["sha256"])
    return lock


def load_lock(path=LOCK):
    return validate_lock(json.loads(path.read_text()))


def fetch(cache, lock):
    cache.mkdir(parents=True, exist_ok=True)
    for item in inputs(lock):
        path = cache / item["archive"]
        if path.is_file() and glx.digest(path) == item["sha256"]:
            continue
        existing = ROOT / "out/vscode/cache/runtime" / item["archive"]
        with tempfile.NamedTemporaryFile(dir=cache, delete=False) as stream:
            temporary = Path(stream.name)
            try:
                if item is lock["wayland"]["xkbcommon"] and existing.is_file() and glx.digest(existing) == item["sha256"]:
                    with existing.open("rb") as source:
                        shutil.copyfileobj(source, stream)
                else:
                    with urllib.request.urlopen(item["url"], timeout=60) as source:
                        shutil.copyfileobj(source, stream)
                stream.flush()
                if glx.digest(temporary) != item["sha256"]:
                    raise ValueError("LWJGL input checksum mismatch: " + item["archive"])
                temporary.replace(path)
            finally:
                temporary.unlink(missing_ok=True)


def wayland_payload(cache, lock):
    wayland = lock["wayland"]
    base = glx.load_lock()
    if glx.digest(glx.LOCK) != lock["base_glx_lock_sha256"]:
        raise ValueError("LWJGL GLX base changed; review Wayland dependencies")
    packages = {row["name"]: (glx.CACHE, row) for row in base["packages"] if row["name"] in {"wayland", "libX11"}}
    packages["libxkbcommon"] = cache, wayland["xkbcommon"]
    result = {}
    files = {"usr/lib/" + name: spec for name, spec in wayland["libraries"].items()}
    files[LEGAL + "upstream/libxkbcommon/LICENSE"] = wayland["notice"]
    for package, (directory, spec) in packages.items():
        archive = directory / spec["archive"]
        if not archive.is_file() or glx.digest(archive) != spec["sha256"]:
            raise ValueError("missing or damaged LWJGL Wayland input: " + spec["archive"])
        selected = {glx.x11_runtime.safe(row["member"]): (name, row) for name, row in files.items()
                    if row["package"] == package}
        with subprocess.Popen(package_command(spec, archive), stdout=subprocess.PIPE) as process:
            with tarfile.open(fileobj=process.stdout, mode="r|") as stream:
                for member in stream:
                    if member.isdir() and member.name in (".", "./"):
                        continue
                    source = glx.x11_runtime.safe(member.name)
                    compose = (package == "libX11" and source.startswith(LOCALE_DIR) and
                               PurePosixPath(source).name in {"Compose", "compose.dir", "locale.alias"})
                    if source not in selected and not compose:
                        continue
                    name, identity = selected.get(source, (source, None))
                    if name in result or not member.isfile() or member.size >= 1024 * 1024:
                        raise ValueError("invalid LWJGL Wayland member: " + name)
                    data = stream.extractfile(member).read()
                    if identity and hashlib.sha256(data).hexdigest() != identity["sha256"]:
                        raise ValueError("LWJGL Wayland member mismatch: " + name)
                    if name.startswith("usr/lib/"):
                        binary = Elf(data)
                        if binary.soname != PurePosixPath(name).name or binary.needed != identity["needed"]:
                            raise ValueError("LWJGL Wayland ELF metadata mismatch: " + name)
                    result[name] = data
            if process.wait():
                raise ValueError("cannot decompress LWJGL Wayland input: " + spec["archive"])
    mandatory = set(files) | {LOCALE_DIR + name for name in
                              ("compose.dir", "locale.alias", "iso8859-1/Compose", "en_US.UTF-8/Compose")}
    if not mandatory <= result.keys():
        raise ValueError("incomplete LWJGL Wayland payload")
    return result


def payload(cache, lock):
    validate_lock(lock)
    for item in inputs(lock):
        p = cache / item["archive"]
        if not p.is_file() or glx.digest(p) != item["sha256"]:
            raise ValueError("missing or damaged LWJGL input: " + item["archive"])
    metadata = (cache / lock["metadata"]["archive"]).read_bytes()
    if hashlib.sha1(metadata).hexdigest() != lock["metadata"]["sha1"]:
        raise ValueError("Minecraft version metadata mismatch")
    official = {library["name"]: library["downloads"]["artifact"] for library in json.loads(metadata)["libraries"]}
    result = {}
    for artifact in lock["artifacts"]:
        data = (cache / artifact["archive"]).read_bytes()
        specification = official[artifact["coordinate"]]
        if (artifact["url"] != specification["url"] or len(data) != specification["size"] or
                hashlib.sha1(data).hexdigest() != specification["sha1"]):
            raise ValueError("LWJGL differs from official Minecraft metadata")
        result[JARS + artifact["archive"]] = data
        selected = {name: spec for name, spec in lock["files"].items()
                    if spec["archive"] == artifact["archive"] and "member" in spec}
        with zipfile.ZipFile(cache / artifact["archive"]) as jar:
            for name, spec in selected.items():
                entries = [m for m in jar.infolist() if m.filename == spec["member"]]
                if len(entries) != 1 or entries[0].file_size != spec["size"]:
                    raise ValueError("invalid LWJGL native archive member")
                native = jar.read(entries[0])
                binary = Elf(native)
                if binary.needed != spec["needed"] or binary.soname != spec["soname"]:
                    raise ValueError("LWJGL native ELF metadata mismatch")
                result[name] = native
    for name, data in result.items():
        if hashlib.sha256(data).hexdigest() != lock["files"][name]["sha256"] or len(data) != lock["files"][name]["size"]:
            raise ValueError("LWJGL selected file mismatch: " + name)
    result.update({LEGAL + "upstream/" + name: data for name, data in reviewed_notices(cache, lock).items()})
    result.update(wayland_payload(cache, lock))
    result[LEGAL + "SOURCE.md"] = (ROOT / "resources/linux-gui/LWJGL_SOURCE.md").read_bytes()
    return result


def check_base(root, lock):
    if root.is_symlink() or root.resolve() == Path("/"):
        raise ValueError("LWJGL requires an owned guest staging root")
    if glx.digest(glx.LOCK) != lock["base_glx_lock_sha256"]:
        raise ValueError("LWJGL GLX base changed; review compatibility")
    glx.verify(root, glx.CACHE, glx.load_lock())


def closure(root):
    # GLFW loads its platform dependencies dynamically.
    return validate_closure(root, ROOTS + glx.ROOTS + WAYLAND_ROOTS,
                            ("/" + LIBRARY.rstrip("/"), "/usr/lib", "/lib", "/lib64"))


def stage(root, cache, lock):
    check_base(root, lock)
    files = payload(cache, lock)
    guest = GuestRoot(root)
    for name, data in files.items():
        try:
            _, path = guest.resolve(name)
        except FileNotFoundError:
            continue
        if name != LEGAL + "SOURCE.md" and glx.digest(path) != hashlib.sha256(data).hexdigest():
            raise ValueError("conflicting installed LWJGL file: " + name)
    for name, data in files.items():
        replace_file(root, name, data, 0o755 if data.startswith(b"\x7fELF") else 0o644)
    record = {"schema": 1, "profile": PROFILE, "lock_sha256": glx.digest(LOCK),
              "files": {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}, "closure": closure(root)}
    replace_file(root, MANIFEST, (json.dumps(record, indent=2) + "\n").encode(), 0o644)
    return verify(root, cache, lock)


def verify(root, cache, lock):
    check_base(root, lock)
    files = payload(cache, lock)
    guest = GuestRoot(root)
    for name, data in files.items():
        path = guest.resolve(name)[1]
        if glx.digest(path) != hashlib.sha256(data).hexdigest():
            raise ValueError("LWJGL installed file changed: " + name)
        if data.startswith(b"\x7fELF") and not path.stat().st_mode & 0o111:
            raise ValueError("LWJGL native executable permission missing: " + name)
    expected = {"schema": 1, "profile": PROFILE, "lock_sha256": glx.digest(LOCK),
                "files": {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}, "closure": closure(root)}
    if json.loads(guest.resolve(MANIFEST)[1].read_text()) != expected:
        raise ValueError("LWJGL installed manifest changed")
    return {"profile": PROFILE, "tracked_files": len(files), "elf_objects": len(expected["closure"])}


def build_probe(root, output):
    verify(root, CACHE, load_lock())
    output.mkdir(parents=True, exist_ok=True)
    java = root / "usr/lib/jvm/jdk-17/bin/javac"
    environment = dict(os.environ)
    for name in ("JAVA_HOME", "CLASSPATH", "JAVA_TOOL_OPTIONS", "JDK_JAVA_OPTIONS", "LD_PRELOAD", "LD_LIBRARY_PATH"):
        environment.pop(name, None)
    classpath = os.pathsep.join(str(root / JARS / (module + "-3.3.2.jar")) for module in MODULES)
    source = ROOT / "tests/LwjglX11Probe.java"
    subprocess.run([str(java), "--release", "17", "-classpath", classpath, "-d", str(output), str(source)],
                   check=True, env=environment)
    return {"source_sha256": glx.digest(source), "lock_sha256": glx.digest(LOCK),
            "classes": {p.name: glx.digest(p) for p in sorted(output.glob("*.class"))}}


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "stage", "verify", "build-probe"))
    parser.add_argument("--root", type=Path)
    parser.add_argument("--cache", type=Path, default=CACHE)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    lock = load_lock()
    if args.command == "fetch":
        fetch(args.cache, lock)
        return
    if args.root is None:
        parser.error("stage, verify and build-probe require --root")
    if args.command == "build-probe":
        if args.output is None:
            parser.error("build-probe requires --output")
        report = build_probe(args.root, args.output)
    else:
        report = (stage if args.command == "stage" else verify)(args.root, args.cache, lock)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
