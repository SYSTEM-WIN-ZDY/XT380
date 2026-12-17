#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build an opt-in, local-only XJ380 image with HMCL and the packaged Minecraft client."""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import sys
import tempfile
import zipfile

if __package__:
    from . import jdk_runtime, minecraft_client_profile, ninja_build, terminal_runtime
    from . import vscode_graphics_runtime as graphics
    from .elf_runtime import Elf, validate_closure
    from .qemu_sdl import display_environment, display_options
else:
    import jdk_runtime
    import minecraft_client_profile
    import ninja_build
    import terminal_runtime
    import vscode_graphics_runtime as graphics
    from elf_runtime import Elf, validate_closure
    from qemu_sdl import display_environment, display_options

ROOT = ninja_build.ROOT
PROFILE = ROOT / "integration/hmcl"
CACHE = Path(os.environ.get("BF_DIR", ROOT / "Bf")) / "hmcl-cache"
GRAPHICS = ROOT / "out/vscode/cache"
LEGAL = "system/licenses/hmcl"
HMCL = "HMCL-3.17.3"
JFX = "21.0.8"
MODULES = ("base", "graphics", "controls")
DEFAULT_CPUS = 6
DEFAULT_MEMORY_MIB = 6144
# The local Demo module is specific to one build of QEMU 10.2.1.
FAST_VIRGL = ROOT / "out/minecraft-120fps/qemu-modules/hw-display-virtio-gpu-gl.so"
FAST_VIRGL_SHA256 = "078b3dbbbb0c49943b1e5ab90f96065bdb54d3fe115b5cdf4f38d9ca233f2c89"
FAST_QEMU_SHA256 = "fa552a45c337a88fe71e1e1af9ebace875f30e88685a6986d9406c92efaf44cb"


def load_lock(path: Path = PROFILE / "runtime.lock.json") -> dict:
    lock = terminal_runtime.load_lock(path)
    expected = {
        HMCL + ".jar", HMCL + ".tar.gz", f"openjfx-{JFX}_linux-x64_bin-sdk.zip",
        "libXtst-1.2.6.tar.xz", "libXtst-1.2.6_1.x86_64.xbps",
        *(f"javafx-{module}-{JFX}-linux.jar" for module in MODULES),
    }
    archives = [p["archive"] for p in lock["packages"]]
    if (lock.get("usage") != "local-compatibility-acceptance" or lock.get("release_image_inclusion") is not False
            or len(archives) != len(expected) or set(archives) != expected
            or set(lock["libraries"]) != {"libXtst.so.6", "libgthread-2.0.so.0"}):
        raise ValueError("unexpected HMCL runtime lock")
    return lock


def copy_inputs(lock: dict, inputs: Path) -> None:
    # Staging can take several minutes. Verify and use the same private snapshot throughout.
    inputs.mkdir()
    for package in lock["packages"]:
        path = CACHE / package["archive"]
        target = inputs / package["archive"]
        if not path.is_file():
            raise FileNotFoundError(f"missing {path}, run the fetch command")
        shutil.copyfile(path, target)
        if terminal_runtime.digest(target) != package["sha256"]:
            raise ValueError(f"damaged {path}, run the fetch command")


def gtk_lock() -> dict:
    """Select only GTK's dependency tree. The base client already supplies glibc, Xkb and udev."""
    lock = graphics.load_lock()
    selected = {}
    pending = ["libgtk-3.so.0"]
    while pending:
        name = pending.pop()
        spec = lock["libraries"].get(name)
        if name in selected or not spec or spec["package"] == "glibc":
            continue
        selected[name] = spec
        pending.extend(spec["needed"])
    packages = {item["package"] for item in selected.values()}
    lock["libraries"] = selected
    lock["packages"] = [item for item in lock["packages"] if item["name"] in packages]
    lock["package_notices"] = {k: v for k, v in lock["package_notices"].items() if v["package"] in packages}
    lock["data_files"] = {}
    return lock


def fetch(lock: dict, gtk: dict) -> None:
    terminal_runtime.fetch(terminal_runtime.cache_path(), terminal_runtime.load_lock())
    jdk_runtime.fetch(jdk_runtime.cache_path(), jdk_runtime.load_lock())
    minecraft_client_profile.fetch()
    graphics.fetch_inputs(GRAPHICS / "runtime", GRAPHICS / "review", gtk)
    terminal_runtime.fetch(CACHE, lock)


def install_library(root: Path, soname: str, data: bytes) -> None:
    path = "usr/lib/" + soname
    existing = root / path
    if existing.is_symlink() or (existing.exists() and existing.read_bytes() != data):
        raise ValueError("conflicting GTK library: " + soname)
    if not existing.exists():
        jdk_runtime.replace_file(root, path, data, 0o755)


def stage_gtk(root: Path, gtk: dict, lock: dict, inputs: Path) -> None:
    # The graphics fixture has its own libudev. Never install it over Minecraft's Mesa runtime.
    with tempfile.TemporaryDirectory(dir=root.parent) as tmp:
        overlay = Path(tmp)
        graphics.stage(overlay, GRAPHICS / "runtime", GRAPHICS / "review", gtk)
        for soname in gtk["libraries"]:
            install_library(root, soname, (overlay / "usr/lib" / soname).read_bytes())
        for path in graphics.CONFIGURATIONS:
            jdk_runtime.replace_file(root, path, (overlay / path).read_bytes(), 0o644)
        (root / LEGAL).mkdir(parents=True, exist_ok=True)
        (overlay / graphics.LEGAL).rename(root / LEGAL / "gtk")

    # Only these two additional SONAMEs are needed by Glass and AWT.
    archives = {p["archive"]: inputs / p["archive"] for p in lock["packages"]}
    archives.update({p["archive"]: GRAPHICS / "runtime" / p["archive"] for p in gtk["packages"]})
    for soname, spec in lock["libraries"].items():
        data = subprocess.check_output(["tar", "-xOf", archives[spec["archive"]], spec["member"]])
        if hashlib.sha256(data).hexdigest() != spec["sha256"] or Elf(data).soname != soname:
            raise ValueError("unexpected HMCL library: " + soname)
        install_library(root, soname, data)


def stage_notices(root: Path, inputs: Path) -> None:
    for archive, member, target in (
        (HMCL + ".tar.gz", HMCL + "/LICENSE", "HMCL/LICENSE"),
        (HMCL + ".tar.gz", HMCL + "/docs/README_zh_Hans.md", "HMCL/README_zh_Hans.md"),
        ("libXtst-1.2.6.tar.xz", "libXtst-1.2.6/COPYING", "libXtst/COPYING"),
    ):
        data = subprocess.check_output(["tar", "-xOf", inputs / archive, member])
        jdk_runtime.replace_file(root, f"{LEGAL}/{target}", data, 0o644)

    with zipfile.ZipFile(inputs / f"openjfx-{JFX}_linux-x64_bin-sdk.zip") as sdk:
        for module in MODULES:
            prefix = f"javafx-sdk-{JFX}/legal/javafx.{module}/"
            for entry in sdk.namelist():
                if entry.startswith(prefix) and not entry.endswith("/"):
                    path = graphics.member_name(entry.removeprefix(prefix))
                    jdk_runtime.replace_file(root, f"{LEGAL}/javafx.{module}/{path}", sdk.read(entry), 0o644)
            if not (root / LEGAL / f"javafx.{module}/LICENSE").is_file():
                raise ValueError("missing JavaFX license: " + module)
    jdk_runtime.replace_file(root, LEGAL + "/runtime.lock.json", (PROFILE / "runtime.lock.json").read_bytes(), 0o644)


def stage_launcher(root: Path, inputs: Path) -> None:
    home = "usr/share/hmcl"
    jdk_runtime.replace_file(root, home + "/HMCL.jar", (inputs / (HMCL + ".jar")).read_bytes(), 0o644)
    for module in MODULES:
        name = f"javafx-{module}-{JFX}-linux.jar"
        jdk_runtime.replace_file(root, home + "/modules/" + name, (inputs / name).read_bytes(), 0o644)
    checks = ["/usr/lib/jvm/jdk-17/lib/libawt_xawt.so", "/usr/lib/libgtk-3.so.0", "/usr/bin/Xwayland"]
    with zipfile.ZipFile(inputs / f"javafx-graphics-{JFX}-linux.jar") as jar:
        for name in jar.namelist():
            if PurePosixPath(name).name == name and name.startswith("lib") and name.endswith(".so"):
                path = home + "/lib/" + name
                jdk_runtime.replace_file(root, path, jar.read(name), 0o755)
                checks.append("/" + path)
    for name, destination, mode in (
        ("hmcl", "usr/bin", 0o755),
        ("hmcl-minecraft", "usr/bin", 0o755),
        ("hmcl.desktop", "apps", 0o644),
        ("instance-game-settings.json", home, 0o644),
        ("options.txt", home, 0o644),
    ):
        jdk_runtime.replace_file(root, destination + "/" + name, (PROFILE / name).read_bytes(), mode)
    closure = validate_closure(root, checks, ("/usr/lib", "/usr/lib/jvm/jdk-17/lib", "/usr/lib/jvm/jdk-17/lib/server"))
    print(f"Verified HMCL graphics and JVM dependencies ({len(closure)} ELF files)", flush=True)


TERRAIN_JAR = "usr/share/hmcl/terrain.jar"
TERRAIN_EXPORT = "--add-exports=java.base/jdk.internal.org.objectweb.asm=ALL-UNNAMED"
TERRAIN_API = (
    "org/joml/joml/1.10.5/joml-1.10.5.jar",
    "org/lwjgl/lwjgl/3.3.2/lwjgl-3.3.2.jar",
    "org/lwjgl/lwjgl-opengl/3.3.2/lwjgl-opengl-3.3.2.jar",
)


def terrain_launcher(source: bytes) -> bytes:
    """Attach only to the packaged game JVM. Preserve HMCL's entire argument vector."""
    marker = b"exec /usr/bin/java17 "
    if source.count(marker) != 1 or b"-javaagent:" in source:
        raise ValueError("Unexpected game wrapper or another Java agent is present")
    args = f"{TERRAIN_EXPORT} -javaagent:/{TERRAIN_JAR} -XX:+UseCompressedOops "
    return source.replace(marker, marker + args.encode("ascii"))


def build_terrain_agent(jdk: Path, libraries: Path) -> bytes:
    """Compile first-party code against the game's already verified APIs, without bundling them."""
    javac = jdk / "bin/javac"
    version = subprocess.check_output([javac, "-version"], text=True).strip()
    if not (version == "javac 17" or version.startswith(("javac 17.", "javac 17 "))):
        raise ValueError(f"The optional terrain agent requires JDK 17, found {version}")
    classpath = os.pathsep.join(str((libraries / path).resolve(strict=True)) for path in TERRAIN_API)
    names = ("Agent", "Animated", "Boundary", "Cpu", "Cull", "Depth", "NearSections", "Opacity", "Snapshot")
    sources = [PROFILE / "terrain" / f"{name}.java" for name in names]
    with tempfile.TemporaryDirectory(prefix="hmcl-terrain-") as directory:
        classes = Path(directory) / "classes"
        classes.mkdir()
        subprocess.run([javac, TERRAIN_EXPORT, "-proc:none", "-implicit:none", "-g:none", "-cp", classpath,
                        "-d", classes, *sources], check=True)
        jar = Path(directory) / "terrain.jar"
        with zipfile.ZipFile(jar, "x") as archive:
            archive.writestr(zipfile.ZipInfo("META-INF/MANIFEST.MF"),
                             b"Manifest-Version: 1.0\r\nPremain-Class: xjdepth.Agent\r\n\r\n")
            for file in sorted((classes / "xjdepth").glob("*.class")):
                archive.writestr(zipfile.ZipInfo("xjdepth/" + file.name), file.read_bytes())
        return jar.read_bytes()


def stage_terrain(root: Path, jdk: Path, *, high_fps: bool = False) -> None:
    libraries = root / "usr/share/minecraft-client/1.20.4/libraries"
    jar = build_terrain_agent(jdk, libraries)
    launcher = terrain_launcher((PROFILE / "hmcl-minecraft").read_bytes())
    seed = (PROFILE / "options.txt").read_bytes()
    if seed.splitlines().count(b"renderDistance:6") != 1 or b"maxFps:" in seed:
        raise ValueError("Unexpected HMCL terrain preset")
    jdk_runtime.replace_file(root, TERRAIN_JAR, jar, 0o644)
    jdk_runtime.replace_file(root, "usr/bin/hmcl-minecraft", launcher, 0o755)
    # Seed only new profiles. The launcher leaves an existing player's options intact.
    distance = 2 if high_fps else 12
    seed = seed.replace(b"renderDistance:6", f"renderDistance:{distance}".encode("ascii"))
    seed = seed.rstrip() + b"\nmaxFps:260\n"
    jdk_runtime.replace_file(root, "usr/share/hmcl/options.txt", seed, 0o644)


def build(image: Path, lock: dict, gtk: dict, *, terrain_jdk: Path | None = None, high_fps: bool = False) -> None:
    if high_fps and terrain_jdk is None:
        raise ValueError("--high-fps requires --terrain-jdk")
    if image.is_symlink() or image.exists():
        raise FileExistsError(f"choose a new path to preserve the existing disk: {image}")
    image.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=image.parent, prefix="hmcl-") as tmp:
        root = Path(tmp) / "root"
        disk = Path(tmp) / "disk.img"
        inputs = Path(tmp) / "inputs"
        copy_inputs(lock, inputs)
        os.environ.update(IMAGE_MINECRAFT_CLIENT17="1", IMAGE_BUSYBOX="1")
        ninja_build.stage_full_system(root, include_linux_compat=False, filesystem="ext4")
        stage_gtk(root, gtk, lock, inputs)
        stage_notices(root, inputs)
        stage_launcher(root, inputs)
        if terrain_jdk is not None:
            stage_terrain(root, terrain_jdk, high_fps=high_fps)
        ninja_build.verify_terminal_runtime(root)
        subprocess.run([
            sys.executable, str(ninja_build.provider_path("tools/make_disk_image.py")),
            "--root", str(root), "--image", str(disk), "--fs", "ext4", "--size-mib", "3400", "--esp-mib", "64",
        ], check=True)
        # Publish only a complete disk, and never replace a concurrent build or a user's saves.
        os.link(disk, image)
    print("Created local HMCL test image", image)


def qemu_command(image: Path, audio: str, *, cpus: int = DEFAULT_CPUS,
                 memory_mib: int = DEFAULT_MEMORY_MIB) -> list[str]:
    if cpus <= 0 or memory_mib <= 0:
        raise ValueError("CPU count and guest memory must be positive")
    # No network adapter or forwarded ports. Both desktops use the same VirtIO GPU.
    return [
        "qemu-system-x86_64", "-machine", "q35", "-accel", "kvm", "-cpu", "host",
        "-smp", str(cpus), "-m", str(memory_mib),
        "-bios", str(ROOT / "OVMF.fd"), "-display", display_options(), "-nic", "none",
        # Keep the VirGL scanout as the only SDL console. QEMU's implicit graphical
        # serial console can break fence creation when the desktop first appears.
        "-serial", "none", "-monitor", "none",
        "-drive", "if=none,id=system,format=raw,file=" + str(image).replace(",", ",,") + ",cache=writeback",
        "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0",
        "-vga", "none", "-device", "virtio-vga-gl", "-device", "virtio-rng-pci",
        "-audiodev", audio + ",id=snd0", "-device", "ich9-intel-hda",
        "-device", ninja_build.qemu_hda_codec() + ",audiodev=snd0",
    ]


def prepare_fast_virgl(command: list[str], env: dict[str, str], directory: Path) -> None:
    executable = shutil.which(command[0])
    if not executable:
        raise FileNotFoundError(command[0])
    qemu = Path(executable).resolve(strict=True)
    if terminal_runtime.digest(qemu) != FAST_QEMU_SHA256:
        raise ValueError("--fast-virgl requires the verified Demo build of QEMU 10.2.1")
    module = FAST_VIRGL.read_bytes()
    if hashlib.sha256(module).hexdigest() != FAST_VIRGL_SHA256:
        raise ValueError("--fast-virgl requires the verified 250 microsecond VirGL module")
    # QEMU searches this directory for *all* modules. Expose just the verified bytes.
    (directory / FAST_VIRGL.name).write_bytes(module)
    command[0] = str(qemu)
    env.pop("LD_PRELOAD", None)
    env["QEMU_MODULE_DIR"] = str(directory)


def warn_if_gpu_busy(env: dict[str, str]) -> None:
    """A single WSLg host sample is advisory. Never delay boot waiting for the GPU to become idle."""
    if env.get("GALLIUM_DRIVER") != "d3d12" or env.get("MESA_D3D12_DEFAULT_ADAPTER_NAME") != "NVIDIA":
        return
    tool = shutil.which("nvidia-smi")
    if not tool:
        return
    try:
        output = subprocess.check_output(
            [tool, "--query-gpu=utilization.gpu,memory.used,memory.total", "--format=csv,noheader,nounits"],
            text=True, timeout=1, stderr=subprocess.DEVNULL,
        )
        # Multiple NVIDIA adapters cannot be matched reliably to Mesa's selection by vendor alone.
        row, = output.strip().splitlines()
        busy, used, total = map(int, row.split(","))
    except (OSError, ValueError, subprocess.SubprocessError):
        return
    if 85 <= busy <= 100 and 0 <= used <= total and total > 0:
        print(f"HMCL 提示：启动前 NVIDIA 显卡占用 {busy}%，显存 {used}/{total} MiB。"
              "其他 3D 程序可能导致游戏卡顿。将继续启动。", file=sys.stderr)


def run(image: Path, *, cpus: int = DEFAULT_CPUS, memory_mib: int = DEFAULT_MEMORY_MIB,
        fast_virgl: bool = False) -> None:
    if not image.is_file():
        raise FileNotFoundError(image)
    os.environ["SUDO"] = "0"
    env = display_environment()
    backend = os.environ.get("AUDIO_BACKEND", "auto")
    if backend == "auto":
        backend, audio_env = ninja_build.auto_qemu_audio()
        env.update(audio_env)
    command = qemu_command(image, backend, cpus=cpus, memory_mib=memory_mib)
    if fast_virgl:
        with tempfile.TemporaryDirectory(prefix="hmcl-virgl-") as private:
            prepare_fast_virgl(command, env, Path(private))
            warn_if_gpu_busy(env)
            subprocess.run(command, env=env, check=True)
    else:
        subprocess.run(command, env=env, check=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("fetch", help="download pinned runtime inputs")
    assemble = commands.add_parser("build", help="assemble from local inputs")
    assemble.add_argument("--image", type=Path, required=True)
    assemble.add_argument("--terrain-jdk", type=Path, metavar="JDK17_HOME",
                          help="build the optional terrain profile with JDK 17 (12 chunks by default)")
    assemble.add_argument("--high-fps", action="store_true",
                          help="seed 2 chunks with no frame rate limit for new players, requires --terrain-jdk")
    boot = commands.add_parser("run", help="boot an offline KVM/VirGL guest")
    boot.add_argument("--image", type=Path, required=True)
    boot.add_argument("--cpus", type=int, default=DEFAULT_CPUS, help="guest vCPUs (default: %(default)s)")
    boot.add_argument("--memory-mib", type=int, default=DEFAULT_MEMORY_MIB, help="guest RAM in MiB (default: %(default)s)")
    boot.add_argument("--fast-virgl", action="store_true", help="use the verified local Demo 250 us VirGL module")
    args = parser.parse_args()
    if args.command == "build" and args.high_fps and args.terrain_jdk is None:
        assemble.error("--high-fps requires --terrain-jdk")
    if args.command == "run" and (args.cpus <= 0 or args.memory_mib <= 0):
        boot.error("--cpus and --memory-mib must be positive")
    ninja_build.require_unlocked(ROOT)
    # Resolve the caller's output before anchoring all relative cache paths to this checkout.
    if args.command != "fetch":
        args.image = args.image.absolute()
    if args.command == "build" and args.terrain_jdk:
        args.terrain_jdk = args.terrain_jdk.absolute()
    os.chdir(ROOT)
    if args.command == "run":
        run(args.image, cpus=args.cpus, memory_mib=args.memory_mib, fast_virgl=args.fast_virgl)
        return
    lock = load_lock()
    gtk = gtk_lock()
    if args.command == "fetch":
        fetch(lock, gtk)
    else:
        build(args.image, lock, gtk, terrain_jdk=args.terrain_jdk, high_fps=args.high_fps)


if __name__ == "__main__":
    main()
