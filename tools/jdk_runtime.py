#!/usr/bin/env python3
"""Provision an optional, pinned Linux OpenJDK, kept separate from the kernel."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path, PurePosixPath
import posixpath
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request

try:
    from tools.build_guard import require_unlocked
    from tools.elf_runtime import GuestRoot, validate_closure
    from tools.terminal_runtime import digest, make_directory
except ModuleNotFoundError:
    from build_guard import require_unlocked
    from elf_runtime import GuestRoot, validate_closure
    from terminal_runtime import digest, make_directory

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "tools/jdk_runtime.lock.json"
MANIFEST = "system/licenses/jdk17/MANIFEST.json"


def load_lock(path: Path = LOCK) -> dict:
    lock = json.loads(path.read_text())
    if lock.get("schema") != 1 or lock.get("architecture") != "x86_64":
        raise ValueError("unsupported JDK runtime lock")
    if PurePosixPath(lock["archive"]).name != lock["archive"] or len(lock["sha256"]) != 64:
        raise ValueError("invalid JDK archive identity")
    if lock["home"] != "usr/lib/jvm/jdk-17":
        raise ValueError("unsupported JDK destination")
    return lock


def cache_path() -> Path:
    return Path(os.environ.get("JDK_CACHEDIR", str(ROOT / "Bf/jdk-cache")))


def fetch(cache: Path, lock: dict) -> Path:
    cache.mkdir(parents=True, exist_ok=True)
    archive = cache / lock["archive"]
    if archive.is_file() and digest(archive) == lock["sha256"]:
        return archive
    with tempfile.NamedTemporaryFile(dir=cache, delete=False) as stream:
        temporary = Path(stream.name)
        try:
            with urllib.request.urlopen(lock["url"], timeout=120) as response:
                shutil.copyfileobj(response, stream)
            stream.flush()
            if digest(temporary) != lock["sha256"]:
                raise ValueError("JDK archive checksum mismatch")
            os.replace(temporary, archive)
        finally:
            temporary.unlink(missing_ok=True)
    return archive


def replace_file(root: Path, name: str, data: bytes, mode: int) -> None:
    directory = make_directory(root, str(PurePosixPath(name).parent))
    # Upstream legal files include mode 0444. Replace the inode rather than
    # reopening it, preserving those permissions across repeated staging.
    with tempfile.NamedTemporaryFile(dir=directory, delete=False) as stream:
        temporary = Path(stream.name)
        try:
            stream.write(data)
            stream.flush()
            temporary.chmod(mode & 0o777)
            os.replace(temporary, root / name)
        finally:
            temporary.unlink(missing_ok=True)


def stage(root: Path, cache: Path, lock: dict, *, with_profile: bool = True) -> None:
    archive = cache / lock["archive"]
    if not archive.is_file() or digest(archive) != lock["sha256"]:
        raise ValueError("missing or damaged locked JDK; run python3 tools/jdk_runtime.py fetch")
    files = {}
    links = []
    prefix = None
    with tarfile.open(archive, "r:gz") as package:
        for member in package:
            parts = PurePosixPath(member.name).parts
            if not parts or member.name.startswith("/") or ".." in parts:
                raise ValueError("unsafe JDK archive member: " + member.name)
            if prefix is None:
                prefix = parts[0]
            if parts[0] != prefix:
                raise ValueError("multiple JDK archive roots")
            if len(parts) == 1:
                continue
            name = lock["home"] + "/" + "/".join(parts[1:])
            if member.isdir():
                make_directory(root, name)
            elif member.isfile():
                if member.size > 512 * 1024 * 1024 or name in files:
                    raise ValueError("invalid JDK archive member: " + member.name)
                stream = package.extractfile(member)
                assert stream is not None
                replace_file(root, name, stream.read(), member.mode)
                files["/" + name] = digest(root / name)
            elif member.issym():
                resolved = posixpath.normpath(posixpath.join(posixpath.dirname(name), member.linkname))
                if member.linkname.startswith("/") or not resolved.startswith(lock["home"] + "/"):
                    raise ValueError("escaping JDK symlink: " + member.name)
                links.append((name, member.linkname))
            else:
                raise ValueError("unsupported JDK archive member: " + member.name)
    for name, target in links:
        make_directory(root, str(PurePosixPath(name).parent))
        destination = root / name
        destination.unlink(missing_ok=True)
        destination.symlink_to(target)
    if with_profile:
        for source, name, mode in (
            (ROOT / "out/jdk17/libxj380jdk17.so", lock["home"] + "/xj380/libxj380jdk17.so", 0o755),
            (ROOT / "resources/jdk17/java17", "usr/bin/java17", 0o755),
            (ROOT / "resources/jdk17/javac17", "usr/bin/javac17", 0o755),
            (ROOT / "resources/jdk17/jar17", "usr/bin/jar17", 0o755),
            (ROOT / "resources/jdk17/jdk17-regression", "usr/bin/jdk17-regression", 0o755),
            (ROOT / "resources/jdk17/jdk17-service-regression", "usr/bin/jdk17-service-regression", 0o755),
        ):
            replace_file(root, name, source.read_bytes(), mode)
            files["/" + name] = digest(root / name)
        sample = make_directory(root, "apps/java")
        replace_file(root, "apps/java/HelloWorld.java", (ROOT / "resources/jdk17/HelloWorld.java").read_bytes(), 0o644)
        compiler_environment = dict(os.environ)
        for name in ("JAVA_HOME", "CLASSPATH", "JAVA_TOOL_OPTIONS", "JDK_JAVA_OPTIONS", "LD_PRELOAD", "LD_LIBRARY_PATH"):
            compiler_environment.pop(name, None)
        # This optional packaging step executes only the SHA-256-verified JDK
        # on the build host. The guest runner independently executes the class.
        subprocess.run([str((root / lock["home"] / "bin/javac").resolve()), "--release", "17",
                        "-d", str(sample), str(sample / "HelloWorld.java")],
                       check=True, env=compiler_environment)
        for name in ("HelloWorld.java", "HelloWorld.class"):
            files["/apps/java/" + name] = digest(sample / name)
        # Ship only regression sources and resources. All of their classes and
        # JARs must be built by javac17/jar17 inside the running guest.
        regression = ROOT / "resources/jdk17/regression"
        for source in sorted(regression.rglob("*")):
            if source.is_file():
                name = "apps/java/regression/" + source.relative_to(regression).as_posix()
                replace_file(root, name, source.read_bytes(), 0o644)
                files["/" + name] = digest(root / name)
        service = ROOT / "resources/jdk17/service"
        for source in sorted(service.rglob("*")):
            if source.is_file():
                name = "apps/java/service/" + source.relative_to(service).as_posix()
                replace_file(root, name, source.read_bytes(), 0o644)
                files["/" + name] = digest(root / name)
    manifest = {"schema": 1, "runtime": lock, "profile": with_profile, "files": files}
    replace_file(root, MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)


def validate(root: Path, lock: dict) -> dict:
    manifest = json.loads((root / MANIFEST).read_text())
    if manifest["runtime"] != lock:
        raise ValueError("JDK manifest does not match the runtime lock")
    guest = GuestRoot(root)
    for name, expected in manifest["files"].items():
        if digest(guest.resolve(name)[1]) != expected:
            raise ValueError("JDK content mismatch: " + name)
    home = "/" + lock["home"]
    # libjvm and core JNI libraries are loaded with dlopen and cannot be
    # discovered from the launcher's DT_NEEDED entries alone.
    programs = [home + "/bin/java", home + "/bin/javac", home + "/bin/jar"]
    if manifest.get("profile"):
        programs.append(home + "/xj380/libxj380jdk17.so")
    programs += [home + "/lib/" + name for name in (
        "server/libjvm.so", "libjava.so", "libjimage.so", "libzip.so", "libnet.so", "libnio.so")]
    return validate_closure(root, programs, (home + "/lib", home + "/lib/server", "/usr/lib64"))


def main() -> None:
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "stage", "verify"))
    parser.add_argument("root", type=Path, nargs="?")
    args = parser.parse_args()
    lock = load_lock()
    if args.command == "fetch":
        print(fetch(cache_path(), lock))
    else:
        if args.root is None:
            parser.error("stage/verify requires a guest staging root")
        if args.command == "stage":
            stage(args.root, cache_path(), lock)
        else:
            print(json.dumps(validate(args.root, lock), indent=2))


if __name__ == "__main__":
    main()
