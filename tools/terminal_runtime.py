#!/usr/bin/env python3
"""Stage and verify the locked Bash/glibc runtime used by every busyterm image."""
from __future__ import annotations

import argparse
import hashlib
import http.client
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tarfile
import tempfile
import urllib.error
import urllib.request

try:
    from tools.elf_runtime import Elf, GuestRoot, validate_closure
    from tools.build_guard import require_unlocked
except ModuleNotFoundError:
    from elf_runtime import Elf, GuestRoot, validate_closure
    from build_guard import require_unlocked

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "tools/terminal_runtime.lock.json"
MANIFEST = "system/licenses/terminal-runtime/MANIFEST.json"
VOID_REPOSITORIES = (
    "https://mirrors.tuna.tsinghua.edu.cn/voidlinux/current",
    "https://repo-default.voidlinux.org/current",
    "https://repo-fastly.voidlinux.org/current",
    "https://mirrors.cicku.me/voidlinux/current",
    "https://mirror.nju.edu.cn/voidlinux/current",
)


def digest(path: Path) -> str:
    checksum = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(1024 * 1024):
            checksum.update(block)
    return checksum.hexdigest()


def cache_path() -> Path:
    return Path(os.environ.get("XBPS_CACHEDIR", str(Path(os.environ.get("BF_DIR", "Bf")) / "xbps-cache")))


def zstd_tool() -> str | None:
    return shutil.which("zstd") or shutil.which(str(Path.home() / ".local/bin/zstd"))


def load_lock(path: Path = LOCK) -> dict:
    lock = json.loads(path.read_text())
    if lock.get("schema") != 1 or lock.get("architecture") != "x86_64":
        raise ValueError("unsupported terminal runtime lock")
    for package in lock["packages"]:
        if Path(package["archive"]).name != package["archive"] or len(package["sha256"]) != 64:
            raise ValueError("invalid locked package identity")
    return lock


def package_urls(url: str, archive: str) -> list[str]:
    # Rolling Void mirrors retire older builds at different times. Only
    # mirror exact package URLs; private or signed URLs must stay on origin.
    if archive.endswith(".xbps") and Path(archive).name == archive:
        candidates = [f"{repo}/{archive}" for repo in VOID_REPOSITORIES]
        if url in candidates:
            return [url] + [candidate for candidate in candidates if candidate != url]
    return [url]


def fetch_package(cache: Path, package: dict, repository: str = "") -> None:
    archive = package["archive"]
    destination = cache / archive
    if destination.is_file() and digest(destination) == package["sha256"]:
        return
    if not package.get("url") and not repository:
        raise ValueError(f"missing download URL for {archive}")
    primary = package.get("url") or repository.rstrip("/") + "/" + archive
    urls = package_urls(primary, archive)
    for index, url in enumerate(urls):
        # Never append a retry to a partial transfer or replace a cache entry
        # before the complete download matches the original package lock.
        descriptor, temporary_name = tempfile.mkstemp(dir=cache)
        temporary = Path(temporary_name)
        try:
            with os.fdopen(descriptor, "wb") as output, urllib.request.urlopen(url, timeout=120) as response:
                shutil.copyfileobj(response, output)
            if digest(temporary) != package["sha256"]:
                raise ValueError(f"package checksum mismatch: {archive}")
            os.replace(temporary, destination)
            return
        except (urllib.error.URLError, TimeoutError, ConnectionError, http.client.IncompleteRead) as error:
            if index + 1 == len(urls):
                raise OSError(f"failed to download {archive} from {url}: {error}") from error
        finally:
            temporary.unlink(missing_ok=True)


def fetch(cache: Path, lock: dict) -> None:
    """Explicit provisioning command; ordinary builds never download a substitute."""
    cache.mkdir(parents=True, exist_ok=True)
    for package in lock["packages"]:
        fetch_package(cache, package, lock.get("repository", ""))


def make_directory(root: Path, name: str) -> Path:
    parts = PurePosixPath(name).parts
    if PurePosixPath(name).is_absolute() or ".." in parts:
        raise ValueError(f"unsafe runtime destination: {name}")
    directory = root
    directory.mkdir(parents=True, exist_ok=True)
    for part in parts:
        directory /= part
        if directory.is_symlink():
            raise ValueError(f"symlink parent in terminal staging: {directory}")
        directory.mkdir(exist_ok=True)
    return directory


def replace_file(root: Path, name: str, data: bytes, mode: int) -> None:
    # A previous overlay must not redirect writes through an absolute symlink.
    make_directory(root, str(PurePosixPath(name).parent))
    path = root / name
    if path.is_symlink():
        path.unlink()
    path.write_bytes(data)
    path.chmod(mode & 0o777)


def package_command(package: dict, archive: Path) -> list[str]:
    # Read package payloads only; never install a package or run its scripts.
    if package.get("format", "xbps") == "deb":
        tool = shutil.which("dpkg-deb")
        if not tool:
            raise FileNotFoundError("dpkg-deb is required to unpack terminal packages; install the host dpkg package")
        return [tool, "--fsys-tarfile", str(archive)]
    if package.get("format", "xbps") != "xbps":
        raise ValueError(f"unsupported terminal package format: {package['format']}")
    tool = zstd_tool()
    if not tool:
        raise FileNotFoundError("zstd is required to unpack terminal packages; install the host zstd package")
    return [tool, "-dc", "--", str(archive)]


def library_search(lock: dict) -> tuple[str, ...]:
    # These are the pinned loader's compiled defaults, without a host cache.
    return tuple(lock.get("library_search", ("/usr/lib64",)))


def stage(root: Path, cache: Path, lock: dict, *, busybox: Path | None = None) -> None:
    for directory in ("usr", "usr/lib", "usr/bin", "lib", "lib64", "etc", "system/licenses/terminal-runtime"):
        make_directory(root, directory)
    # Cached paths can take precedence over the default search we validate.
    # Rebuilds must not inherit a cache from another distribution/runtime.
    (root / "etc/ld.so.cache").unlink(missing_ok=True)
    archives = []
    for package in lock["packages"]:
        archive = cache / package["archive"]
        if not archive.is_file():
            raise FileNotFoundError(f"missing locked terminal package: {archive}; "
                                    "run python3 tools/terminal_runtime.py fetch (or restore the verified cache)")
        if digest(archive) != package["sha256"]:
            raise ValueError(f"locked terminal package checksum mismatch: {archive}")
        archives.append((package, archive, package_command(package, archive)))

    installed: set[str] = set()
    library_names: set[str] = set()
    links: list[tuple[str, str]] = []
    for package, archive, command in archives:
        with subprocess.Popen(command, stdout=subprocess.PIPE) as process:
            assert process.stdout is not None
            with tarfile.open(fileobj=process.stdout, mode="r|") as members:
                for member in members:
                    name = member.name.removeprefix("./")
                    parts = PurePosixPath(name).parts
                    if member.name.startswith("/") or ".." in parts:
                        raise ValueError(f"unsafe package member: {member.name}")
                    glibc = package["name"].startswith("glibc")
                    library_dir = package.get("library_directory", "usr/lib")
                    library = glibc and str(PurePosixPath(name).parent) == library_dir
                    # JDK 17 derives native filename encoding from libc's
                    # locale; C.UTF-8 data belongs to this same pinned glibc.
                    utf8_locale = glibc and name.startswith("usr/lib/locale/C.utf8/")
                    gconv = glibc and name.startswith("usr/lib/x86_64-linux-gnu/gconv/")
                    selected = (library or utf8_locale or gconv or name == "usr/bin/bash"
                                or name.startswith("usr/share/licenses/")
                                or (package["name"] == "bash" and name.startswith("etc/bash/")))
                    if library:
                        # Keep the existing image ABI at /usr/lib; aliases
                        # below also populate the Ubuntu loader's multiarch paths.
                        name = "usr/lib/" + parts[-1]
                    if (package.get("format") == "deb" and
                            name == f"usr/share/doc/{package['binary_package']}/copyright"):
                        name = f"system/licenses/terminal-runtime/{package['name']}.copyright"
                        selected = True
                    if name == "props.plist":
                        name = f"system/licenses/terminal-runtime/{package['name']}.plist"
                        selected = True
                    if not selected or member.isdir():
                        continue
                    # Unversioned links and linker scripts belong to the
                    # development profile. In particular /lib/libc.so is musl,
                    # while glibc programs require the versioned libc.so.6.
                    if library and name.endswith(".so") and member.issym():
                        continue
                    if member.size > 64 * 1024 * 1024 or name in installed:
                        raise ValueError(f"invalid or duplicate runtime member: {name}")
                    if member.isfile():
                        stream = members.extractfile(member)
                        assert stream is not None
                        data = stream.read()
                        if library and name.endswith(".so") and not data.startswith(b"\x7fELF"):
                            continue
                        replace_file(root, name, data, member.mode)
                    elif member.issym():
                        links.append((name, member.linkname))
                    else:
                        raise ValueError(f"unsupported runtime member type: {name}")
                    installed.add(name)
                    if library:
                        library_names.add(parts[-1])
            if process.wait():
                raise ValueError(f"cannot decompress runtime package: {archive}")
    for name, target in links:
        make_directory(root, str(PurePosixPath(name).parent))
        destination = root / name
        destination.unlink(missing_ok=True)
        destination.symlink_to(target)
    guest = GuestRoot(root)
    # Replace active host glibc aliases as well as /lib64's interpreter. Keeping
    # base /lib directories permits musl to coexist without merging ABI families.
    aliases = {root / "lib", root / "lib64"}
    for directory in library_search(lock):
        if directory.endswith("-linux-gnu"):
            aliases.add(make_directory(root, directory.lstrip("/")))
    for parent in (root / "lib", root / "usr/lib"):
        aliases.update(path for path in parent.glob("*-linux-gnu") if path.is_dir() and not path.is_symlink())
    for directory in aliases:
        for name in library_names:
            destination = directory / name
            destination.unlink(missing_ok=True)
            destination.symlink_to(os.path.relpath(root / "usr/lib" / name, directory))
            installed.add(destination.relative_to(root).as_posix())
    lib64 = root / "usr/lib64"
    if not lib64.exists() and not lib64.is_symlink():
        lib64.symlink_to("lib")
    if guest.resolve("/usr/lib64")[0] != "/usr/lib":
        raise ValueError("/usr/lib64 must resolve to the locked /usr/lib runtime")
    installed.update("usr/lib64/" + name for name in library_names)
    if busybox is not None:
        binary = Elf.read(busybox)
        if binary is None or binary.interpreter or binary.needed:
            raise ValueError("busyterm rescue BusyBox must be a static x86_64 ELF")
        replace_file(root, "apps/busybox/busybox", busybox.read_bytes(), 0o755)
        installed.add("apps/busybox/busybox")
        # Upstream scripts use #!/usr/bin/env; npm lifecycle scripts use /bin/sh.
        # Keep existing package-provided commands, and supply the minimal native
        # image with the already installed, independent userspace executables.
        for name, target in (("usr/bin/env", "../../apps/busybox/busybox"),
                             ("bin/sh", "../usr/bin/bash")):
            make_directory(root, str(PurePosixPath(name).parent))
            path = root / name
            if not path.exists() and not path.is_symlink():
                path.symlink_to(target)
                installed.add(name)
    replace_file(root, "system/resources/busyterm/bashrc",
                 (ROOT / "resources/busyterm/bashrc").read_bytes(), 0o644)
    installed.add("system/resources/busyterm/bashrc")
    replace_file(root, "system/resources/environment/bash.sh",
                 (ROOT / "resources/environment/bash.sh").read_bytes(), 0o644)
    installed.add("system/resources/environment/bash.sh")
    for license_name in ("GPL-3", "LGPL-2.1"):
        destination = "system/licenses/terminal-runtime/" + license_name
        replace_file(root, destination, (ROOT / "resources/licenses/terminal-runtime" / license_name).read_bytes(), 0o644)
        installed.add(destination)
    files = {"/" + name: digest(guest.resolve(name)[1]) for name in sorted(installed)}
    manifest = {"schema": 1, "packages": lock["packages"], "files": files,
                "defaults": list(library_search(lock)), "lock_sha256": hashlib.sha256(
                    json.dumps(lock, sort_keys=True).encode()).hexdigest()}
    replace_file(root, MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)


def publish_host_library_aliases(root: Path, defaults: tuple[str, ...] = ("/usr/lib64",)) -> None:
    """Expose additional host toolchain dependencies to the pinned loader.

    The locked glibc files and prepared package libraries always take precedence.
    RPATHs for LLVM's own directory remain intact. No host cache is copied.
    """
    guest = GuestRoot(root)
    for parent in (root / "lib", root / "usr/lib"):
        for directory in sorted(parent.glob("*-linux-gnu")):
            if not directory.is_dir() or directory.is_symlink():
                continue
            for path in sorted(directory.glob("*.so*")):
                if not path.is_file():
                    continue
                _, real = guest.resolve(path.relative_to(root).as_posix())
                binary = Elf.read(real)
                if binary is None or not binary.soname or PurePosixPath(binary.soname).name != binary.soname:
                    continue
                alias = root / "usr/lib" / binary.soname
                if not alias.exists() and not alias.is_symlink():
                    alias.symlink_to(os.path.relpath(real, alias.parent))
    # Ubuntu searches multiarch directories before /usr/lib. Preserve the
    # prepared package root's SONAME precedence there too, without redirecting
    # a host-only library back through its own /usr/lib alias.
    directories = [make_directory(root, name.lstrip("/")) for name in defaults if name.endswith("-linux-gnu")]
    if not directories:
        return
    for path in sorted((root / "usr/lib").glob("*.so*")):
        if not path.is_file():
            continue
        _, real = guest.resolve(path.relative_to(root).as_posix())
        binary = Elf.read(real)
        if binary is None or not binary.soname or PurePosixPath(binary.soname).name != binary.soname:
            continue
        for directory in directories:
            alias = directory / binary.soname
            if alias == real:
                continue
            alias.unlink(missing_ok=True)
            alias.symlink_to(os.path.relpath(real, directory))


def validate(root: Path, lock: dict) -> dict:
    guest = GuestRoot(root)
    cache = root / "etc/ld.so.cache"
    if cache.exists() or cache.is_symlink():
        raise ValueError("image ld.so.cache would override the locked runtime search paths")
    preload = root / "etc/ld.so.preload"
    if preload.exists() or preload.is_symlink():
        _, resolved = guest.resolve("/etc/ld.so.preload")
        if any(line.split("#", 1)[0].strip() for line in resolved.read_text().splitlines()):
            raise ValueError("image ld.so.preload would override the locked runtime")
    manifest = json.loads(guest.resolve(MANIFEST)[1].read_text())
    expected = hashlib.sha256(json.dumps(lock, sort_keys=True).encode()).hexdigest()
    if manifest.get("schema") != 1 or manifest.get("lock_sha256") != expected:
        raise ValueError("image terminal runtime does not match tools/terminal_runtime.lock.json")
    for name, checksum in manifest["files"].items():
        if digest(guest.resolve(name)[1]) != checksum:
            raise ValueError(f"terminal runtime changed after locked staging: {name}")
    for name in ("/usr/bin/bash", "/usr/lib/libc.so.6", "/lib64/ld-linux-x86-64.so.2"):
        if name not in manifest["files"]:
            raise ValueError(f"terminal manifest omits required file: {name}")
    programs = ["/usr/bin/bash"]
    musl_programs = []
    for directory in ("usr/bin", "usr/libexec", "apps"):
        for path in sorted((root / directory).rglob("*")):
            if not path.is_file() or path.is_symlink():
                continue
            with path.open("rb") as stream:
                header = stream.read(20)
            if header[:4] != b"\x7fELF" or header[16:18] == b"\x01\0":
                continue
            binary = Elf.read(path)
            if binary and binary.interpreter:
                name = "/" + path.relative_to(root).as_posix()
                if binary.interpreter.endswith("/ld-linux-x86-64.so.2"):
                    programs.append(name)
                elif binary.interpreter.endswith("/ld-musl-x86_64.so.1"):
                    musl_programs.append(name)
                elif binary.interpreter.startswith("/system/lib/"):
                    # Native XJ380 loaders have their own integration tests.
                    guest.resolve(binary.interpreter)
                else:
                    raise ValueError(f"unsupported image ELF interpreter: {name}: {binary.interpreter}")
    closure = validate_closure(root, programs, library_search(lock))
    if musl_programs:
        closure.update(validate_closure(root, musl_programs, ("/lib", "/usr/lib")))
    return {"programs": len(set(programs + musl_programs)), "objects": len(closure), "locked_packages": lock["packages"]}


def main() -> None:
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "stage", "verify"))
    parser.add_argument("root", type=Path, nargs="?")
    args = parser.parse_args()
    lock = load_lock()
    try:
        if args.command == "fetch":
            fetch(cache_path(), lock)
        elif args.root is None:
            parser.error("stage/verify require a root directory")
        elif args.command == "stage":
            busybox = Path(os.environ.get("APP_BUSYBOX", "resources/apps/busybox"))
            stage(args.root, cache_path(), lock, busybox=busybox if os.environ.get("IMAGE_BUSYBOX", "1") == "1" else None)
            publish_host_library_aliases(args.root, library_search(lock))
        else:
            print(json.dumps(validate(args.root, lock), indent=2))
    except (OSError, ValueError, tarfile.TarError) as error:
        parser.exit(1, f"terminal runtime: {error}\n")


if __name__ == "__main__":
    main()
