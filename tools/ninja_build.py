#!/usr/bin/env python3
from __future__ import annotations

import argparse
import glob
import hashlib
import importlib.util
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

if __name__ == "__main__":
    sys.dont_write_bytecode = True

try:
    from tools.build_guard import require_unlocked
    from tools.prepare_nvidia_firmware import prepare as prepare_nvidia_firmware
except ModuleNotFoundError:
    from build_guard import require_unlocked
    from prepare_nvidia_firmware import prepare as prepare_nvidia_firmware


ROOT = Path(__file__).resolve().parents[1]

# Recent QEMU versions do not expose use-timer on hda-output.
DEFAULT_HDA_CODEC = "hda-output"


def qemu_hda_codec() -> str:
    """Preserve the timer workaround when this QEMU supports it."""
    if "HDA_CODEC" in os.environ:
        return os.environ["HDA_CODEC"]
    try:
        result = subprocess.run(["qemu-system-x86_64", "-device", "hda-output,help"],
                                capture_output=True, text=True, timeout=10, check=False)
    except (OSError, subprocess.TimeoutExpired):
        return DEFAULT_HDA_CODEC
    if result.returncode == 0 and re.search(r"(?m)^\s*use-timer\s*[=<]", result.stdout):
        return DEFAULT_HDA_CODEC + ",use-timer=off"
    return DEFAULT_HDA_CODEC

DEFAULT_AUDIO_BACKEND = "auto"
# Retain the tuned SDL queue when native host audio is unavailable.
SDL_AUDIO_BACKEND = "sdl,out.buffer-count=8"

# The kernel/driver/lib sources live inside the provider repository recorded in
# tools/kernel_provider.json.  Resolve these paths from the manifest instead of
# hard-coding directory names so a provider move cannot break staging again.
PROVIDER_CONFIG = ROOT / "tools/kernel_provider.json"

XBPS_BOOTSTRAP_BASE = (
    "base-minimal bash dash coreutils findutils sed grep gawk diffutils gzip tar "
    "bzip2 util-linux ncurses tzdata which fastfetch gcc binutils make strace "
    "inetutils bind-utils curl"
)


def env(name: str, default: str) -> str:
    value = os.environ.get(name)
    return default if value is None else value


def env_bool(name: str, default: str) -> bool:
    return env(name, default) == "1"


def load_provider_config() -> dict:
    """Load tools/kernel_provider.json, the manifest shared with gen_ninja.py."""
    try:
        return json.loads(PROVIDER_CONFIG.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise SystemExit(f"cannot load tools/kernel_provider.json: {error}") from error


def provider_base() -> str:
    """Return the provider repository directory that owns kernel/driver/lib."""
    base = str(load_provider_config().get("provider_base", "OpenXJ380")).strip("/")
    if not base:
        raise SystemExit("kernel provider_base must be a non-empty string")
    return base


def provider_path(*parts: str) -> Path:
    """Resolve a path inside the kernel provider repository."""
    return ROOT.joinpath(provider_base(), *parts)


def uid_root(prefix: str) -> Path:
    return Path(f"/tmp/{prefix}-{os.getuid()}")


def run(args: list[str], *, cwd: Path = ROOT, env_extra: dict[str, str] | None = None) -> None:
    proc_env = os.environ.copy()
    if env_extra:
        proc_env.update(env_extra)
    subprocess.run(args, cwd=str(cwd), env=proc_env, check=True)


def shell(command: str, *, cwd: Path = ROOT, env_extra: dict[str, str] | None = None) -> None:
    proc_env = os.environ.copy()
    if env_extra:
        proc_env.update(env_extra)
    subprocess.run(["bash", "-lc", command], cwd=str(cwd), env=proc_env, check=True)


def capture(args: list[str]) -> str:
    try:
        return subprocess.check_output(args, cwd=str(ROOT), text=True, stderr=subprocess.DEVNULL).strip()
    except Exception:
        return ""


def chmod_rw(path: Path) -> None:
    shell(f'chmod -R u+rwX "{path}" 2>/dev/null || true')


def reset_dir(path: Path, *, explain_fix: bool = False) -> None:
    chmod_rw(path)
    if path.exists() or path.is_symlink():
        try:
            shutil.rmtree(path)
        except Exception:
            if explain_fix:
                print(f"Cannot remove {path}; fix ownership with:", file=sys.stderr)
                print(f"  sudo chown -R {os.getuid()}:{os.getgid()} {path}", file=sys.stderr)
            raise


def cp(src: str | Path, dst: str | Path) -> None:
    run(["cp", "-a", str(src), str(dst)])


def cp_glob(pattern: str, dst: str | Path) -> None:
    matches = sorted(glob.glob(str(ROOT / pattern)))
    if not matches:
        raise FileNotFoundError(pattern)
    run(["cp", "-a", *matches, str(dst)])


def rm_rf(path: str | Path) -> None:
    run(["rm", "-rf", str(path)])


def mkdir(path: str | Path) -> None:
    Path(path).mkdir(parents=True, exist_ok=True)


def stage_base(root: Path) -> None:
    run(["sh", "tools/stage_image_base.sh", str(root)])


def host_gcc_triple() -> str:
    return capture([env("HOST_GCC", "gcc"), "-dumpmachine"])


def stage_selfhost_user(root: Path) -> None:
    for rel in ("apps/include", "apps/lib", "apps/third_party", "apps/liballoc-x86_64.a"):
        rm_rf(root / rel)
    mkdir(root / "apps/third_party")
    cp(ROOT / "include", root / "apps/include")
    cp(provider_path("lib"), root / "apps/lib")
    cp(ROOT / "liballoc-x86_64.a", root / "apps/liballoc-x86_64.a")
    for rel in ("third_party/mbedtls-src", "third_party/litehtml", "third_party/libvterm"):
        cp(ROOT / rel, root / "apps/third_party")
    shell(f'find "{root / "apps/third_party"}" -type d -name .git -prune -exec rm -rf {{}} +')


def stage_fastfetch(root: Path) -> None:
    source = ROOT / Path(env("APP_FASTFETCH", "resources/apps/fastfetch")).expanduser()
    executable = root / "apps/fastfetch/fastfetch"
    mkdir(executable.parent)
    run(["cp", "-aL", str(source), str(executable)])
    executable.chmod(0o755)
    run([env("STAGE_ELF_DEPS", "tools/stage_elf_deps.sh"), str(root), str(source)])


def stage_final_fastfetch_command(root: Path) -> None:
    command = root / "usr/bin/fastfetch"
    if not command.is_symlink() and command.is_file() and os.access(command, os.X_OK):
        return
    mkdir(command.parent)
    command.unlink(missing_ok=True)
    command.symlink_to("../../apps/fastfetch/fastfetch")


def stage_linux_compat(root: Path) -> None:
    stage_selfhost_user(root)
    cp(ROOT / "resources/musl/ld-musl-x86_64.so.1", root / "lib/ld-musl-x86_64.so.1")
    cp(ROOT / "resources/musl/libc.so", root / "lib/libc.so")
    cp(ROOT / "resources/musl/libc.musl-x86_64.so.1", root / "lib/libc.musl-x86_64.so.1")
    cp(ROOT / "resources/musl/libgcc_s.so.1", root / "lib/libgcc_s.so.1")
    if (ROOT / "lolcat_100.0.1-3_all.deb").exists():
        cp(ROOT / "lolcat_100.0.1-3_all.deb", root / "apps/lolcat.deb")
    cp(ROOT / "1.c", root / "apps/1.c")

    stage_env = {
        "IMAGE_TOOLCHAIN": env("IMAGE_TOOLCHAIN", "clang"),
        "HOST_GCC": env("HOST_GCC", "gcc"),
        "HOST_CLANG": env("HOST_CLANG", "clang"),
        "HOST_CLANGXX": env("HOST_CLANGXX", "clang++"),
        "HOST_LLVM_AR": env("HOST_LLVM_AR", "llvm-ar"),
        "HOST_LLVM_RANLIB": env("HOST_LLVM_RANLIB", "llvm-ranlib"),
        "STAGE_ELF_DEPS": env("STAGE_ELF_DEPS", "tools/stage_elf_deps.sh"),
    }
    run(["sh", env("STAGE_IMAGE_TOOLCHAIN", "tools/stage_image_toolchain.sh"), str(root)], env_extra=stage_env)
    stage_fastfetch(root)

    package_manager = env("IMAGE_PACKAGE_MANAGER", "xbps")
    if package_manager == "xbps":
        run(
            ["sh", env("STAGE_IMAGE_XBPS", "tools/stage_image_xbps.sh"), str(root)],
            env_extra={
                "IMAGE_BUSYBOX": env("IMAGE_BUSYBOX", "1"),
                "APP_BUSYBOX": env("APP_BUSYBOX", "resources/apps/busybox"),
                "STAGE_ELF_DEPS": env("STAGE_ELF_DEPS", "tools/stage_elf_deps.sh"),
            },
        )
        if env("XBPS_BOOTSTRAP", XBPS_BOOTSTRAP_BASE):
            prepared = Path(env("XBPS_PREPARE_ROOT", "Bf/xbps-root"))
            if not (prepared / "var/db/xbps").is_dir():
                print(f"missing prepared xbps root: {prepared}", file=sys.stderr)
                print("run: ninja prepare", file=sys.stderr)
                raise SystemExit(1)
            run(
                ["sh", env("STAGE_PREPARED_ROOT", "tools/stage_prepared_root.sh"), str(prepared), str(root)],
                env_extra={"IMAGE_BUSYBOX": env("IMAGE_BUSYBOX", "1")},
            )
    elif package_manager != "none":
        print(f"unsupported IMAGE_PACKAGE_MANAGER={package_manager} (expected xbps or none)", file=sys.stderr)
        raise SystemExit(1)


def copy_app(root: Path, source: str, directory: str, executable: str | None = None) -> None:
    """Every application has its own permission boundary, including small demos."""
    destination = root / directory
    destination.mkdir(parents=True, exist_ok=True)
    cp(ROOT / "out" / source, destination / (executable or source))


def copy_epf_rtld(root: Path) -> None:
    mkdir(root / "system/lib/epf")
    mkdir(root / "apps/epf-dynamic-demo")
    cp(ROOT / "out/ld-epf-x86_64.epf", root / "system/lib/ld-epf-x86_64.epf")
    cp(ROOT / "out/libepf-demo.eps", root / "system/lib/epf/libepf-demo.eps")
    for name in ("libepf-runtime.eps", "libepf-tls.eps", "libepf-tls-ie.eps", "libepf-cxx-tls.eps"):
        cp(ROOT / "out" / name, root / "system/lib/epf" / name)
    cp(ROOT / "out/epf-tls-demo.epf", root / "apps/epf-dynamic-demo/epf-tls-demo.epf")
    cp(ROOT / "out/epf-cxx-tls-demo.epf", root / "apps/epf-dynamic-demo/epf-cxx-tls-demo.epf")
    mkdir(root / "system/include")
    cp(provider_path("include/epf_runtime.h"), root / "system/include/epf_runtime.h")
    cp(ROOT / "out/epf-dynamic-demo.epf", root / "apps/epf-dynamic-demo/epf-dynamic-demo.epf")
    cp(provider_path("docs/EPF.md"), root / "apps/epf-dynamic-demo/README.md")


def copy_native_rtld(root: Path) -> None:
    mkdir(root / "system/lib")
    for name in ("ld-xj380-x86_64.so.1", "libnative-demo.so.1", "libxapi.so.1",
                 "libnative-runtime.so.1", "libnative-tls.so.1", "libnative-tls-ie.so.1", "libnative-cxx-tls.so.1"):
        cp(ROOT / "out" / name, root / "system/lib" / name)
    copy_app(root, "native-dynamic-demo.elf", "apps/native-dynamic-demo")
    for name in ("native-tls-demo.elf", "native-cxx-tls-demo.elf"):
        copy_app(root, name, "apps/native-dynamic-demo")
    mkdir(root / "system/include")
    cp(provider_path("include/native_runtime.h"), root / "system/include/native_runtime.h")
    cp(provider_path("docs/ELF_DYNAMIC_LINKING.md"), root / "apps/native-dynamic-demo/README.md")
    mkdir(root / "user")
    for name in ("rtld-demo.elf", "librtld-demo.so.1", "xapi-demo.elf", "libxapi-demo.so.1"):
        cp(ROOT / "out" / name, root / "user" / name)
    cp(ROOT / "user/rtld_demo/README.md", root / "user/README-rtld-demo.md")
    cp(ROOT / "user/xapi_demo/README.md", root / "user/README-xapi-demo.md")


def copy_system_apps(root: Path) -> None:
    copy_native_rtld(root)
    copy_epf_rtld(root)
    for name in ("shell", "login", "dock", "snippingtool", "desktop", "fmanager", "taskmgr",
                 "ctrlmenu", "xarchive", "xjver", "elfrun", "launcher", "filedlg", "calendar", "netcfg",
                 "shortcutprops", "wayland", "linux-gui", "x11", "mountiso"):
        copy_app(root, f"{name}.elf", f"apps/system/{name}")
    cp(ROOT / "docs/LINUX_GUI.md", root / "apps/system/wayland/README.md")
    cp(ROOT / "docs/LINUX_GUI.md", root / "apps/system/linux-gui/README.md")
    cp(ROOT / "docs/X11.md", root / "apps/system/linux-gui/AUTO_LAUNCH.md")
    cp(ROOT / "docs/X11.md", root / "apps/system/x11/README.md")
    (root / "config/xingji-pinyin/users").mkdir(parents=True, exist_ok=True)
    copy_app(root, "inmeth_pinyin.elf", "apps/xingji-pinyin")
    copy_app(root, "pinyin_settings.elf", "apps/xingji-pinyin", "settings.elf")
    for name in ("calc", "texter", "alarmclock", "xphoton", "picturer", "gallery", "audio-player", "nut",
                 "xmlviewer"):
        copy_app(root, f"{name}.elf", f"apps/builtin/{name}")
    copy_app(root, "browser-runtime.elf", "apps/builtin/browser", "browser.elf")
    cp(ROOT / "graphics/icon/audio-player.png", root / "apps/builtin/audio-player/icon.png")
    cp(ROOT / "graphics/icon/picviewer.png", root / "apps/builtin/gallery/icon.png")
    cp(ROOT / "docs/GALLERY.md", root / "apps/builtin/gallery/README.md")
    for name in ("busyterm", "bcms-sp", "sigtest", "posixdemo", "libctest", "msgtest",
                 "animation-demo", "audio-demo", "mp3-decode", "highlight-demo", "permission-demo", "gfxperf",
                 "netperf", "super_pi"):
        copy_app(root, f"{name}.elf", f"apps/{name}")
    cp(ROOT / "docs/GRAPHICS_PERFORMANCE.md", root / "apps/gfxperf/README.md")
    copy_app(root, "dyn-hello", "apps/dyn-hello")
    cp(ROOT / "docs/PERMISSIONS_TESTING.md", root / "apps/permission-demo/README.md")


def copy_linux_gui_resources(root: Path) -> None:
    mkdir(root / "system/resources/linux-gui")
    cp(ROOT / "resources/linux-gui/xkb-us-keymap", root / "system/resources/linux-gui")
    mkdir(root / "system/licenses/linux-gui/xkeyboard-config")
    cp_glob("resources/licenses/linux-gui/xkeyboard-config/*", root / "system/licenses/linux-gui/xkeyboard-config")
    cp(ROOT / "resources/licenses/linux-gui/SOURCE.md", root / "system/licenses/linux-gui/SOURCE.md")


def copy_common_assets(root: Path) -> None:
    cp(ROOT / "resources/星星点灯.mp3", root / "xaudio-test.mp3")
    (root / "system/docs").mkdir(parents=True, exist_ok=True)
    cp(ROOT / "resources/activept.cfk", root / "system/activept.cfk")
    cp(ROOT / "docs/XARCHIVE.md", root / "system/docs")
    cp(ROOT / "docs/PERMISSIONS_TESTING.md", root / "system/docs")
    cp(ROOT / "docs/GALLERY.md", root / "system/docs")
    cp(ROOT / "docs/SHORTCUTS.md", root / "system/docs")
    cp(ROOT / "docs/EXT4.md", root / "system/docs")
    cp(ROOT / "docs/EXT4_LICENSE_AUDIT.md", root / "system/docs")
    cp(ROOT / "docs/GRAPHICS_2D.md", root / "system/docs")
    cp(ROOT / "docs/GRAPHICS_GPU.md", root / "system/docs")
    KERNEL_MODULES.copy_gpu_licenses(ROOT, root)
    cp(provider_path("docs/IDE.md"), root / "system/docs")
    cp(provider_path("docs/IDE_LICENSE_AUDIT.md"), root / "system/docs")
    ext4_notices = root / "system/licenses/native-ext4"
    mkdir(ext4_notices)
    cp(provider_path("LICENSE"), ext4_notices / "LICENSE")
    cp(provider_path("driver/fs/ext4/PROVENANCE.md"), ext4_notices)
    cp(provider_path("driver/fs/ext4/SOURCE.json"), ext4_notices)
    cp(provider_path("driver/fs/ext4/REFERENCES.json"), ext4_notices)
    cp(provider_path("driver/fs/ext4/LWEXT4_BSD_NOTICE.txt"), ext4_notices)
    ide_notices = root / "system/licenses/native-ide"
    mkdir(ide_notices)
    cp(provider_path("LICENSE"), ide_notices / "LICENSE")
    cp(provider_path("driver/ide/PROVENANCE.md"), ide_notices)
    cp(provider_path("driver/ide/SOURCE.json"), ide_notices)
    ntfs_notices = root / "system/licenses/native-ntfs"
    iso_notices = root / "system/licenses/native-iso9660"
    mkdir(iso_notices)
    cp(provider_path("LICENSE"), iso_notices / "LICENSE")
    for name in ("PROVENANCE.md", "SOURCE.json", "REFERENCES.json"):
        cp(provider_path("driver/fs/iso9660") / name, iso_notices)
    cp(provider_path("docs/ISO9660.md"), root / "system/docs/ISO9660.md")
    mkdir(ntfs_notices)
    for name in ("PROVENANCE.md", "SOURCE.json", "REFERENCES.json", "UINXED_LICENSE.txt", "UINXED_NOTICE.txt",
                 "DISCUTILS_LICENSE.txt", "DISCUTILS_NOTICE.txt"):
        cp(provider_path("driver/fs/ntfs") / name, ntfs_notices)
    cp(provider_path("docs/NTFS.md"), root / "system/docs/NTFS.md")
    cp(provider_path("docs/NTFS_WRITE_DESIGN.md"), root / "system/docs/NTFS_WRITE_DESIGN.md")
    cp(provider_path("docs/NTFS_WINDOWS_ACCEPTANCE.md"), root / "system/docs/NTFS_WINDOWS_ACCEPTANCE.md")
    cp(provider_path("resources/licenses/es1371.txt"), root / "system/licenses/es1371.txt")
    lwip_notices = root / "system/licenses/third-party/lwip"
    mkdir(lwip_notices)
    cp(provider_path("licenses/lwip-notice-full.txt"), lwip_notices)
    uacpi_notices = root / "system/licenses/third-party/uacpi"
    mkdir(uacpi_notices)
    for name in ("LICENSE", "SOURCE.json"):
        cp(provider_path("third_party/uacpi") / name, uacpi_notices)
    mp3_licenses = root / "system/licenses/dr_mp3"
    mp3_licenses.mkdir(parents=True, exist_ok=True)
    for name in ("LICENSE.MIT-0", "LICENSE.CC0-1.0", "SOURCE.md"):
        cp(ROOT / "third_party/dr_mp3" / name, mp3_licenses)
    (root / "system/licenses/inmeth_pinyin").mkdir(parents=True, exist_ok=True)
    cp(ROOT / "user/inmeth_pinyin/data/LICENSE.pinyin-data", root / "system/licenses/inmeth_pinyin")
    for name in ("LICENSE.phrase-pinyin-data", "LICENSE.jieba", "SOURCES.json"):
        cp(ROOT / "user/inmeth_pinyin/data" / name, root / "system/licenses/inmeth_pinyin")
    cp(ROOT / "font/ttf/XJ380F.ttf", root / "system/resources/font")
    cp(ROOT / "font/ttf/XJ380C.ttf", root / "system/resources/font")
    cp(ROOT / "font/ttf/XJ380L.ttf", root / "system/resources/font")
    cp(ROOT / "font/ttf/XJ380B.ttf", root / "system/resources/font")
    mkdir(root / "system/licenses/fonts")
    cp_glob("resources/licenses/fonts/*", root / "system/licenses/fonts")
    cp(ROOT / "font/ttf/FONTS.json", root / "system/licenses/fonts/FONTS.json")
    copy_linux_gui_resources(root)
    cp_glob("graphics/window/theme/skyglass/*.*", root / "system/resources/theme/skyglass")
    cp(ROOT / "graphics/peek.png", root / "system/resources/foxland")
    cp_glob("graphics/logo/*.png", root / "system/resources")
    cp_glob("graphics/icon/*.*", root / "system/resources/icon")
    cp(ROOT / "user/xphoton/assets/xphoton.png", root / "system/resources/icon")
    (root / "system/licenses/xphoton").mkdir(parents=True, exist_ok=True)
    cp(ROOT / "user/xphoton/assets/LICENSE.LodePNG", root / "system/licenses/xphoton")
    (root / "system/licenses/gallery").mkdir(parents=True, exist_ok=True)
    cp(ROOT / "user/xphoton/assets/LICENSE.LodePNG", root / "system/licenses/gallery")


_module_spec = importlib.util.spec_from_file_location("kernel_modules", provider_path("tools/kernel_modules.py"))
KERNEL_MODULES = importlib.util.module_from_spec(_module_spec)
_module_spec.loader.exec_module(KERNEL_MODULES)


def copy_modules(root: Path) -> None:
    builtin_xhci = env_bool("BUILTIN_XHCI", "1")
    module_names = KERNEL_MODULES.module_artifacts(builtin_xhci, enable_gpu=False)
    module_names.extend(("gpu.sys", "graphics.sys"))
    destination = root / "system/mod"
    mkdir(destination)
    for name in KERNEL_MODULES.MODULE_NAMES:
        rm_rf(destination / f"{name}.km")
    if builtin_xhci:
        rm_rf(destination / "xhci.sys")
    rm_rf(destination / "graphics.km")
    for module_name in module_names:
        cp(ROOT / "out" / module_name, destination)
    try:
        KERNEL_MODULES.stage_image_wifi(root, ROOT)
    except (OSError, ValueError) as error:
        raise SystemExit(f"Intel Wi-Fi image staging: {error}") from error


def copy_stardust_examples(root: Path) -> None:
    for name in ("helloworld", "layout", "duckchat"):
        if (ROOT / f"out/{name}.elf").is_file():
            copy_app(root, f"{name}.elf", f"apps/builtin/{name}")


def fix_links(root: Path) -> None:
    shell(f'find "{root}" -xtype l -delete')
    shell(
        "find "
        + str(root)
        + r""" -type l -exec sh -c 'for lnk do tmp=${lnk}.xj380-copy; cp -aL "$lnk" "$tmp" 2>/dev/null && rm -f "$lnk" && mv "$tmp" "$lnk" || { rm -rf "$tmp"; rm -f "$lnk"; }; done' sh {} +"""
    )


def stage_native_environment(root: Path) -> None:
    """Use actual executable directories: /apps itself is not searched recursively."""
    path = root / "system/system.env"
    template = (ROOT / "resources/environment/system.env").read_text()
    if path.exists() and path.read_text() != template:
        return
    directories = ["/usr/local/sbin", "/usr/sbin", "/sbin", "/usr/local/bin", "/usr/bin", "/bin"]
    native = sorted({"/" + executable.parent.relative_to(root).as_posix()
                     for suffix in ("*.elf", "*.epf", "*.sh")
                     for executable in (root / "apps").rglob(suffix) if executable.is_file()})
    for directory in native + ["/apps", "/system"]:
        if directory not in directories:
            directories.append(directory)
    entry = "PATH=" + ":".join(directories)
    if len(entry.encode()) + 1 > 4096:
        raise ValueError("installed application PATH exceeds the native environment entry limit")
    path.write_text(template[:template.index("PATH=")] + entry + "\n")


def stage_full_system(root: Path, *, include_linux_compat: bool, filesystem: str = "ext4") -> None:
    if filesystem not in ("fat32", "ext4"):
        raise ValueError("filesystem must be fat32 or ext4")
    minecraft_client = env_bool("IMAGE_MINECRAFT_CLIENT17", "0")
    if minecraft_client and filesystem != "ext4":
        raise SystemExit("IMAGE_MINECRAFT_CLIENT17=1 requires an ext4 system filesystem")
    stage_base(root)
    cp(ROOT / "user/fmanager/fm_bg.png", root / "system/resources/image")
    cp(ROOT / "out/BOOTX64.efi", root / "EFI/BOOT/BOOTX64.EFI")
    cp(ROOT / "out/kernel.krl", root / "system")
    copy_system_apps(root)
    if include_linux_compat:
        stage_linux_compat(root)
    if env_bool("XJ380_FINAL_RELEASE_MODE", "0"):
        if not include_linux_compat:
            stage_fastfetch(root)
        stage_final_fastfetch_command(root)
    copy_common_assets(root)
    copy_modules(root)
    # The optional client has its own verified destinations for its build inputs.
    resources = sorted(path for path in (ROOT / "resources").glob("*") if path.name != "minecraft-client17")
    run(["cp", "-a", *map(str, resources), str(root / "system/resources")])
    copy_stardust_examples(root)
    # busyterm is included even in the native image. Its shell is mandatory,
    # independent of optional host toolchains and the prepared XBPS overlay.
    # Apply the locked runtime LAST so no host/package copy can replace it.
    stage_terminal_runtime(root)
    if minecraft_client or any(env_bool(option, "0") for option in ("IMAGE_JDK17", "IMAGE_MAVEN17", "IMAGE_MINECRAFT17")):
        run([sys.executable, "tools/jdk_runtime.py", "stage", str(root)])
        run([sys.executable, "tools/jdk_runtime.py", "verify", str(root)])
    if env("IMAGE_NODE24", "0") == "1":
        run([sys.executable, "tools/node_runtime.py", "stage", str(root)])
    if env("IMAGE_MAVEN17", "0") == "1":
        run([sys.executable, "tools/maven_runtime.py", "stage", str(root)])
        run([sys.executable, "tools/maven_runtime.py", "verify", str(root)])
    if env("IMAGE_MINECRAFT17", "0") == "1":
        run([sys.executable, "tools/minecraft_runtime.py", "stage", str(root)])
        run([sys.executable, "tools/minecraft_runtime.py", "verify", str(root)])
    if minecraft_client:
        run([sys.executable, "tools/minecraft_client_profile.py", "stage", str(root)])
    stage_native_environment(root)
    if filesystem == "fat32":
        fix_links(root)
    # Package roots contain their own distro identity; the final image is XJ380.
    run(["sh", "tools/stage_os_release.sh", str(root)])
    verify_terminal_runtime(root)
    if env("IMAGE_NODE24", "0") == "1":
        run([sys.executable, "tools/node_runtime.py", "verify", str(root)])


def stage_terminal_runtime(root: Path) -> None:
    run([sys.executable, "tools/terminal_runtime.py", "stage", str(root)])


def verify_terminal_runtime(root: Path) -> None:
    run([sys.executable, "tools/terminal_runtime.py", "verify", str(root)])


def stage_linux_runtime(root: Path) -> None:
    """The standalone staging command must finalize the same locked runtime."""
    stage_linux_compat(root)
    stage_terminal_runtime(root)
    verify_terminal_runtime(root)


def prepare() -> None:
    minecraft_client = env_bool("IMAGE_MINECRAFT_CLIENT17", "0")
    if env("IMAGE_NODE24", "0") == "1":
        run([sys.executable, "tools/node_runtime.py", "fetch"])
    run([sys.executable, "tools/terminal_runtime.py", "fetch"])
    if minecraft_client or any(env_bool(option, "0") for option in ("IMAGE_JDK17", "IMAGE_MAVEN17", "IMAGE_MINECRAFT17")):
        run([sys.executable, "tools/jdk_runtime.py", "fetch"])
    if env("IMAGE_MAVEN17", "0") == "1":
        run([sys.executable, "tools/maven_runtime.py", "fetch"])
    if env("IMAGE_MINECRAFT17", "0") == "1":
        run([sys.executable, "tools/minecraft_runtime.py", "fetch"])
    if minecraft_client:
        run([sys.executable, "tools/minecraft_client_profile.py", "fetch"])
    if env("IMAGE_PACKAGE_MANAGER", "xbps") == "xbps" and env("XBPS_BOOTSTRAP", XBPS_BOOTSTRAP_BASE):
        root = Path(env("XBPS_PREPARE_ROOT", "Bf/xbps-root"))
        marker = root / ".xj380-bootstrap-complete"
        chmod_rw(root)
        rm_rf(root)
        run(
            ["sh", env("STAGE_XBPS_BOOTSTRAP", "tools/stage_xbps_bootstrap.sh"), str(root)],
            env_extra={
                "IMAGE_BUSYBOX": env("IMAGE_BUSYBOX", "1"),
                "XBPS_BOOTSTRAP": env("XBPS_BOOTSTRAP", XBPS_BOOTSTRAP_BASE),
                "XBPS_BOOTSTRAP_BASE": env("XBPS_BOOTSTRAP_BASE", XBPS_BOOTSTRAP_BASE),
                "BF_DIR": env("BF_DIR", "Bf"),
            },
        )
        marker.touch()
    else:
        print(f"Nothing to prepare for IMAGE_PACKAGE_MANAGER={env('IMAGE_PACKAGE_MANAGER', 'xbps')}")


def installer_prepare() -> None:
    if env("IMAGE_PACKAGE_MANAGER", "xbps") != "xbps" or not env("XBPS_BOOTSTRAP", XBPS_BOOTSTRAP_BASE):
        return
    root = Path(env("XBPS_PREPARE_ROOT", "Bf/xbps-root"))
    marker = root / ".xj380-bootstrap-complete"
    if marker.is_file() or (root / "usr/bin/gcc").is_file():
        return
    print(f"Preparing installer xbps root: {root}")
    prepare()


def vdisk_filesystem(filesystem: str | None = None) -> str:
    """Resolve the system filesystem at packaging time, after any CLI override."""
    filesystem = (env("VDISK_FS", "ext4") if filesystem is None else filesystem).lower()
    if filesystem not in ("fat32", "ext4"):
        raise SystemExit("VDISK_FS must be fat32 or ext4")
    return filesystem


def load_wine_runtime():
    try:
        from tools import wine_runtime
    except ModuleNotFoundError:
        import wine_runtime
    return wine_runtime


def stage_complete_system(root: Path) -> None:
    """Share the ext4 desktop between complete disks and the installed system."""
    runtime = load_wine_runtime()
    try:
        # Provision missing locked archives before the base needs the terminal
        # runtime. A verified cache is sufficient for a fully offline rebuild.
        runtime.fetch()
    except (OSError, ValueError) as error:
        raise SystemExit(f"Wine dependencies: {error}") from error
    stage_full_system(root, include_linux_compat=True, filesystem="ext4")
    try:
        runtime.stage_desktop(root)
    except (OSError, ValueError) as error:
        raise SystemExit(f"Wine desktop: {error}") from error


def vdisk(*, complete: bool, filesystem: str | None = None, image_path: Path | None = None) -> None:
    filesystem = vdisk_filesystem(filesystem)
    image = ROOT / (image_path or Path(env("VDISK_IMAGE", "XJ380.img")))
    vdisk_root = Path(env("VDISK_ROOT", f"/tmp/xj380-vdisk-{os.getuid()}/XJ380"))
    if image.resolve().is_relative_to(vdisk_root.resolve()):
        raise SystemExit("VDISK_IMAGE must be outside VDISK_ROOT")
    reset_dir(vdisk_root, explain_fix=True)
    # A Wine prefix needs Unix symlinks and drive names such as dosdevices/c:.
    if complete and filesystem == "ext4":
        stage_complete_system(vdisk_root)
    else:
        stage_full_system(vdisk_root, include_linux_compat=complete, filesystem=filesystem)
    command = [sys.executable, str(provider_path("tools", "make_disk_image.py")),
               "--root", str(vdisk_root), "--image", str(image), "--fs", filesystem,
               "--sudo", env("VDISK_SUDO", "")]
    for variable, option in (("VDISK_SIZE_MIB", "--size-mib"), ("VDISK_ESP_MIB", "--esp-mib")):
        if variable in os.environ:
            command += [option, os.environ[variable]]
    if filesystem == "fat32" and os.environ.get("VDISK_FAT_MIB"):
        command += ["--fat-mib", os.environ["VDISK_FAT_MIB"]]
    run(command)
    reset_dir(vdisk_root, explain_fix=True)


def build_gtavc_image() -> None:
    if __package__:
        from . import gtavc_image
    else:
        import gtavc_image

    try:
        gtavc_image.build(stage_full_system, provider_path("tools", "make_disk_image.py"))
    except (OSError, ValueError) as error:
        raise SystemExit(f"GTAVC image: {error}") from error


def desktop_component_hashes(*extra: str) -> dict[str, str]:
    components = ("BOOTX64.efi", "kernel.krl", "gpu.sys", "graphics.sys", "wayland.elf", "linux-gui.elf",
                  "login.elf", "desktop.elf", "elfrun.elf", *extra)
    return {name: hashlib.sha256((ROOT / "out" / name).read_bytes()).hexdigest() for name in components}


def vscode_component_hashes() -> dict[str, str]:
    return desktop_component_hashes()


def vscode_image_metadata_path(image: Path) -> Path:
    return image.with_name(image.name + ".vscode.json")


def build_desktop_disk_image(stage: Path, image: Path, *, size_mib: int | None = None) -> None:
    spec = importlib.util.spec_from_file_location(
        "desktop_make_disk_image", provider_path("tools/make_disk_image.py"))
    image_tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(image_tool)
    image_tool.build_image(stage, image, filesystem="ext4", esp_mib=64, size_mib=size_mib,
                           sudo=env("VDISK_SUDO", ""))


def build_vscode_disk_image(stage: Path, image: Path) -> None:
    build_desktop_disk_image(stage, image)


def ensure_vscode_image(image: Path) -> None:
    try:
        from tools import vscode_graphics_runtime, vscode_runtime
    except ModuleNotFoundError:
        import vscode_graphics_runtime
        import vscode_runtime

    if image.is_symlink():
        raise SystemExit(f"Refusing to use a symlink as the VS Code image: {image}")
    image = image.resolve()
    metadata_path = vscode_image_metadata_path(image)
    package_lock = vscode_runtime.load_lock()
    graphics_lock = vscode_graphics_runtime.load_lock()
    lock_identity = {
        "version": package_lock["version"],
        "package_sha256": package_lock["sha256"],
        "graphics_lock_sha256": hashlib.sha256(
            json.dumps(graphics_lock, sort_keys=True).encode()).hexdigest(),
        "wifi_firmware": (hashlib.sha256(KERNEL_MODULES.WIFI_FIRMWARE_PINS.read_bytes()).hexdigest()
                          if KERNEL_MODULES.wifi_firmware_enabled() else None),
        "final_fastfetch": env_bool("XJ380_FINAL_RELEASE_MODE", "0"),
    }
    components = vscode_component_hashes()

    if image.exists():
        if not image.is_file() or not metadata_path.is_file() or metadata_path.is_symlink():
            raise SystemExit(f"Existing image is not a managed VS Code test image: {image}")
        try:
            metadata = json.loads(metadata_path.read_text())
        except (OSError, json.JSONDecodeError) as error:
            raise SystemExit(f"Cannot read VS Code image metadata {metadata_path}: {error}") from error
        if metadata.get("image_type") != "local-vscode-acceptance":
            raise SystemExit(f"Existing image is not a managed VS Code test image: {image}")
        if (metadata.get("schema") != 1 or metadata.get("release_image_inclusion") is not False or
                metadata.get("locks") != lock_identity):
            raise SystemExit("The existing VS Code image uses a different package/runtime lock. "
                             "Choose another VSCODE_IMAGE path to preserve it.")
        if metadata.get("components") != components:
            raise SystemExit("The existing VS Code image predates the current XJ380 build. "
                             "Choose another VSCODE_IMAGE path to preserve it.")
        print(f"Reusing local VS Code image: {image}")
        return

    cache = ROOT / "out/vscode/cache"
    vscode_runtime.verified_archive(cache, package_lock)
    image.parent.mkdir(parents=True, exist_ok=True)
    lock_path = image.with_name(image.name + ".package.lock")
    try:
        descriptor = os.open(lock_path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    except FileExistsError as error:
        raise SystemExit(f"Another VS Code image packaging run owns {lock_path}") from error
    try:
        os.close(descriptor)
        descriptor = -1
        stage_parent = Path(env("VSCODE_STAGE_PARENT", "/tmp"))
        stage_parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="xj380-vscode-stage-", dir=stage_parent) as temporary:
            stage = Path(temporary) / "root"
            stage_full_system(stage, include_linux_compat=False, filesystem="ext4")
            vscode_runtime.stage(stage, cache, package_lock)
            vscode_graphics_runtime.stage(
                stage, cache / "runtime", cache / "review", graphics_lock)
            package_report = vscode_runtime.validate(stage, package_lock)
            graphics_report = vscode_graphics_runtime.validate(stage, graphics_lock)
            build_vscode_disk_image(stage, image)
            metadata = {
                "schema": 1,
                "image_type": "local-vscode-acceptance",
                "release_image_inclusion": False,
                "locks": lock_identity,
                "components": components,
                "package_validation": package_report,
                "graphics_validation": graphics_report,
                "network": "disabled",
            }
            pending = metadata_path.with_name(metadata_path.name + ".tmp")
            pending.write_text(json.dumps(metadata, indent=2) + "\n")
            os.replace(pending, metadata_path)
    finally:
        if descriptor >= 0:
            os.close(descriptor)
        lock_path.unlink(missing_ok=True)
    print(f"Packaged local VS Code image: {image}")


def desktop_qemu_command(image: Path, serial: Path, prefix: str, memory_mib: str, *, nic: str = "none",
                         bus: str = "ahci") -> list[str]:
    try:
        from tools.qemu_acceleration import cpu_arguments
    except ModuleNotFoundError:
        from qemu_acceleration import cpu_arguments

    requested_accel = env(f"{prefix}_ACCEL", "auto").lower()
    if requested_accel == "auto":
        try:
            descriptor = os.open("/dev/kvm", os.O_RDWR | os.O_CLOEXEC)
            os.close(descriptor)
            requested_accel = "kvm"
        except OSError:
            requested_accel = "tcg"
            print(f"KVM is unavailable; using TCG. Set {prefix}_ACCEL=kvm to require KVM.", flush=True)
    try:
        acceleration = cpu_arguments(requested_accel)
    except (OSError, ValueError) as error:
        raise SystemExit(f"Cannot use {prefix}_ACCEL={requested_accel}: {error}") from error
    if requested_accel == "kvm":
        print("QEMU acceleration: KVM", flush=True)
    else:
        print("QEMU acceleration: TCG", flush=True)

    image_arg = str(image).replace(",", ",,")
    if bus == "nvme":
        disk = ["-device", "nvme,drive=system,serial=XJ380-DESKTOP,bootindex=0"]
    elif bus == "ahci":
        disk = ["-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    else:
        raise ValueError("expected ahci or nvme for the desktop disk")
    return [
        env(f"{prefix}_QEMU", "qemu-system-x86_64"), "-machine", "q35", *acceleration,
        "-m", env(f"{prefix}_MEMORY_MIB", memory_mib), "-smp", env(f"{prefix}_CPUS", "4"),
        "-bios", str(ROOT / "OVMF.fd"), "-display", env(f"{prefix}_DISPLAY", "gtk"),
        "-boot", "strict=on", "-no-reboot", "-object", "rng-builtin,id=rng0",
        "-device", "virtio-rng-pci,rng=rng0", "-device", "qemu-xhci,id=xhci",
        "-device", "usb-kbd,bus=xhci.0,port=1", "-device", "usb-mouse,bus=xhci.0,port=2",
        "-nic", nic, "-drive", f"if=none,id=system,format=raw,file={image_arg},cache=writeback",
        *disk,
        "-serial", "file:" + str(serial), "-monitor", "stdio",
    ]


def vscode_qemu_command(image: Path, serial: Path) -> list[str]:
    return desktop_qemu_command(image, serial, "VSCODE", "6144")


def linux_app_qemu_command(image: Path, serial: Path, prefix: str, default_network: str, *,
                           bus: str = "ahci") -> list[str]:
    mode = env(f"{prefix}_NETWORK", default_network)
    if mode not in ("none", "user"):
        raise ValueError(f"{prefix}_NETWORK must be none or user")
    nic = "user,model=e1000" if mode == "user" else "none"
    return desktop_qemu_command(image, serial, prefix, "7168", nic=nic, bus=bus)


def firefox_qemu_command(image: Path, serial: Path) -> list[str]:
    return linux_app_qemu_command(image, serial, "FIREFOX", "none")


def qq_cpu_model(qemu: str, model: str) -> str:
    # XJ380 saves x87 and SSE state only (XCR0=3). Some Linux libraries
    # dispatch on CPUID alone, without first checking XGETBV. Keep the
    # accelerated CPU and its scalar/SSE features, but hide YMM/ZMM paths.
    disabled = {"avx", "avx2", "f16c", "fma", "fma4", "xop", "avx512f"}
    try:
        help_text = subprocess.run([qemu, "-cpu", "help"], capture_output=True, text=True,
                                   errors="replace", check=True, timeout=5).stdout
    except (OSError, subprocess.SubprocessError):
        help_text = ""
    # Newer accelerators also advertise independent extensions. Unknown
    # feature properties are fatal on older QEMU versions.
    for flag in help_text.split():
        if re.fullmatch(r"avx[a-z0-9-]*|vaes|vpclmulqdq", flag):
            disabled.add(flag)
    return model + "".join(f",{flag}=off" for flag in sorted(disabled))


def qq_qemu_command(image: Path, serial: Path) -> list[str]:
    # Prefer the DMA completion queue for QQ's frequent small journal writes.
    # Both transports use the same raw image and honor guest flush requests.
    command = linux_app_qemu_command(image, serial, "QQ", "user", bus=env("QQ_DISK_BUS", "nvme"))
    cpu = command.index("-cpu") + 1
    command[cpu] = qq_cpu_model(command[0], command[cpu])
    return command


def firefox(command: str) -> None:
    try:
        from tools import firefox_runtime
    except ModuleNotFoundError:
        import firefox_runtime

    linux_desktop_app(command, "Firefox", firefox_runtime, firefox_qemu_command)


def qq(command: str) -> None:
    try:
        from tools import qq_runtime
    except ModuleNotFoundError:
        import qq_runtime

    # Auto-sizing leaves less than 300 MiB free before QQ creates its profile.
    # Reserve a 2 GiB root plus the ESP and GPT padding on new QQ disks.
    linux_desktop_app(command, "QQ", qq_runtime, qq_qemu_command, "busyterm.elf", "x11.elf", "e1000.sys",
                      "netserver.sys", size_mib=2048 + 64 + 2)


def linux_desktop_app(command: str, product: str, runtime, qemu_command, *extra_components: str,
                      size_mib: int | None = None) -> None:
    name = product.lower()
    try:
        if command == f"{name}-fetch":
            runtime.fetch()
            return
        image = ROOT / env(f"{name.upper()}_IMAGE", f"out/{name}/XJ380-{name}.img")
        def build_disk(stage, destination):
            build_desktop_disk_image(stage, destination, size_mib=size_mib)

        runtime.ensure_image(image, desktop_component_hashes(*extra_components), stage_full_system, build_disk)
        if command == name:
            serial = image.with_name(image.stem + "-serial.log")
            if serial.is_symlink():
                raise ValueError(f"refusing to write serial output through a symlink: {serial}")
            run(qemu_command(image, serial))
    except (OSError, ValueError) as error:
        raise SystemExit(f"{product}: {error}") from error


def wine_qemu_command(image: Path, serial: Path) -> list[str]:
    return desktop_qemu_command(image, serial, "WINE", "3072", bus=env("WINE_DISK_BUS", "ahci"))


def wine(command: str) -> None:
    wine_runtime = load_wine_runtime()

    try:
        if command == "wine-fetch":
            wine_runtime.fetch()
            return
        if command == "wine-installer-iso":
            # Keep both packages, boot files and ISO staging off the ordinary
            # installer paths. The large system tree can exhaust a tmpfs /tmp.
            with tempfile.TemporaryDirectory(prefix="xj380-installer-wine-", dir="/var/tmp") as temporary:
                work = Path(temporary)
                system_pak, root_pak = work / "system-payload.pak", work / "installer-root.pak"
                boot_root = work / "installer-boot"
                installer_system_stage(root_path=work / "system-root", output_path=system_pak, boot_path=boot_root)
                installer_root_stage(root_path=work / "installer-root", output_path=root_pak)
                make_installer_iso(work / "iso-root", root_pak, system_pak, boot_root, wine_installer=True)
            return
        image = ROOT / env("WINE_IMAGE", "out/wine/XJ380-wine-gui.img")
        components = desktop_component_hashes("busyterm.elf", "x11.elf", "fmanager.elf")
        wine_runtime.ensure_image(image, components, stage_full_system)
        if command == "wine":
            serial = image.with_name(image.stem + "-serial.log")
            if serial.is_symlink():
                raise ValueError(f"refusing a serial output symlink: {serial}")
            run(wine_qemu_command(image, serial))
    except (OSError, ValueError) as error:
        raise SystemExit(f"Wine: {error}") from error


def vscode() -> None:
    image_value = Path(env("VSCODE_IMAGE", "out/vscode/XJ380-vscode.img"))
    image = image_value if image_value.is_absolute() else ROOT / image_value
    if image.is_symlink():
        raise SystemExit(f"Refusing to use a symlink as the VS Code image: {image}")
    image = image.resolve()
    serial = image.with_name(image.stem + "-serial.log")
    command = vscode_qemu_command(image, serial)
    ensure_vscode_image(image)
    print("Starting the local VS Code desktop image with networking disabled.", flush=True)
    run(command)


def portable_usb() -> None:
    # One disposable stage, removed after success or failure. The completed
    # regular image is the only large retained artifact.
    image = ROOT / env("USB_IMAGE", "XJ380-USB.img")
    nvidia_firmware = env("USB_NVIDIA_FIRMWARE_DIR", "")
    with tempfile.TemporaryDirectory(prefix="xj380-usb-stage-", dir=env("USB_WORK_DIR", "/var/tmp")) as folder:
        root = Path(folder) / "root"
        stage_full_system(root, include_linux_compat=True, filesystem="fat32")
        if nvidia_firmware:
            try:
                prepare_nvidia_firmware(Path(nvidia_firmware), family=env("USB_NVIDIA_FAMILY", "blackwell"),
                                        system_root=root)
            except (OSError, ValueError) as error:
                raise SystemExit(f"NVIDIA USB firmware: {error}") from error
            profile = root / "config/graphics/backend.conf"
            profile.parent.mkdir(parents=True, exist_ok=True)
            profile.write_text("nvidia-open\n", encoding="ascii")
        run([sys.executable, "tools/make_usb_image.py", "--root", str(root), "--image", str(image),
             "--size-mib", env("USB_SIZE_MIB", "auto"), "--esp-mib", env("USB_ESP_MIB", "64"),
             "--spare-mib", env("USB_SPARE_MIB", "128")])


def prepare_fat32_installer_boot(root: Path) -> None:
    # Firmware can expose both FAT volumes. Only the ESP should carry the
    # default EFI entry; keep the coordinator's source bytes elsewhere on root.
    source = root / "EFI/BOOT/BOOTX64.EFI"
    destination = root / "system/boot/BOOTX64.EFI"
    if not source.is_file() or source.is_symlink() or destination.exists():
        raise ValueError("expected one regular FAT32 installer boot payload")
    destination.parent.mkdir(parents=True, exist_ok=True)
    source.rename(destination)


def installer_system_stage(*, filesystem: str | None = None, root_path: Path | None = None,
                           output_path: Path | None = None, boot_path: Path | None = None) -> None:
    filesystem = env("INSTALLER_FS", "ext4") if filesystem is None else filesystem
    if filesystem != "ext4":
        raise SystemExit("INSTALLER_FS must be ext4")
    installer_prepare()
    root = root_path or Path(env("INSTALLER_SYSTEM_ROOT", f"/tmp/xj380-installer-{os.getuid()}/system-root"))
    reset_dir(root)
    stage_complete_system(root)
    # Boot files remain ordinary files on the medium; only root data enters PAK2.
    boot_root = boot_path or Path(env("INSTALLER_BOOT_ROOT", "out/installer-boot"))
    reset_dir(boot_root)
    mkdir(boot_root / "EFI/XJ380")
    cp(ROOT / "out/BOOTX64.efi", boot_root / "EFI/XJ380/BOOTX64.EFI")
    cp(ROOT / "out/kernel.krl", boot_root / "EFI/XJ380/kernel.krl")
    shutil.rmtree(root / "EFI", ignore_errors=True)
    (root / "system/kernel.krl").unlink(missing_ok=True)
    command = ["python3", env("MAKE_PAK", "tools/make_pak.py"), str(root),
               str(output_path or Path(env("INSTALLER_SYSTEM_PAK", "out/system-payload.pak")))]
    # PAK2 retains ext4 links and metadata without duplicating linked files.
    command += ["--format", "pak2"]
    run(command)


def installer_root_stage(*, root_path: Path | None = None, output_path: Path | None = None) -> None:
    root = root_path or Path(env("INSTALLER_ROOT", f"/tmp/xj380-installer-{os.getuid()}/installer-root"))
    reset_dir(root)
    for rel in (
        "apps",
        "apps/system",
        "apps/builtin",
        "config",
        "config/network",
        "config/xingji-pinyin/users",
        "system/wsod",
        "system/resources/font",
        "system/resources/theme/skyglass",
        "system/resources/icon",
        "system/resources/image",
        "tmp",
    ):
        mkdir(root / rel)
    cp(ROOT / "docs/CONFIG.md", root / "config/README.md")
    cp(ROOT / "docs/ENVIRONMENT.md", root / "config/ENVIRONMENT.md")
    cp(ROOT / "resources/environment/system.env", root / "system/system.env")
    mkdir(root / "system/mod")
    for name in ("gpu.sys", "graphics.sys"):
        cp(ROOT / "out" / name, root / "system/mod" / name)
    copy_app(root, "installer.elf", "apps/installer")
    copy_app(root, "shell.elf", "apps/system/shell")
    copy_app(root, "filedlg.elf", "apps/system/filedlg")
    copy_native_rtld(root)
    copy_epf_rtld(root)
    copy_common_assets(root)
    cp(ROOT / "resources/svg", root / "system/resources/svg")
    cp(ROOT / "resources/environment", root / "system/resources/environment")
    stage_native_environment(root)
    run(["python3", env("MAKE_PAK", "tools/make_pak.py"), str(root),
         str(output_path or Path(env("INSTALLER_ROOT_PAK", "out/installer-root.pak")))])


def installer_iso() -> None:
    make_installer_iso(env("INSTALLER_ISO_ROOT", f"/tmp/xj380-installer-{os.getuid()}/iso-root"),
                       env("INSTALLER_ROOT_PAK", "out/installer-root.pak"),
                       env("INSTALLER_SYSTEM_PAK", "out/system-payload.pak"),
                       env("INSTALLER_BOOT_ROOT", "out/installer-boot"))


def make_installer_iso(stage: str | Path, root_pak: str | Path, system_pak: str | Path,
                       boot_root: str | Path, *, wine_installer: bool = False) -> None:
    run(["sh", env("MAKE_INSTALLER_ISO", "tools/make_installer_iso.sh"), str(stage),
         "out/BOOTX64.efi", "out/kernel.krl", str(root_pak), str(system_pak), str(boot_root)],
        env_extra={"WINE_INSTALLER": "1" if wine_installer else "complete"})


def vmdk() -> None:
    (ROOT / "XJ380.vmdk").unlink(missing_ok=True)
    run(["qemu-img", "convert", "-O", "vmdk", env("VDISK_IMAGE", "XJ380.img"), "XJ380.vmdk"])


def qemu_use_sudo() -> bool:
    if "SUDO" in os.environ:
        return env_bool("SUDO", "0")
    return env_bool("KVM", "1") and not os.access("/dev/kvm", os.R_OK | os.W_OK)


def qemu_prefix(audio_env: dict[str, str] | None = None, *, noninteractive: bool = False) -> list[str]:
    """Use the same executable, identity and audio environment for probes and the VM."""
    audio_env = audio_env or {}
    if qemu_use_sudo():
        settings = {"DISPLAY": env("DISPLAY", "")}
        if os.environ.get("XAUTHORITY"):
            settings["XAUTHORITY"] = os.environ["XAUTHORITY"]
        for name in ("GDK_BACKEND", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "PULSE_SERVER", "PULSE_COOKIE", "PULSE_SINK",
                     "PULSE_SOURCE", "PULSE_LATENCY_MSEC", "SDL_AUDIODRIVER", "SDL_VIDEODRIVER", "PIPEWIRE_REMOTE",
                     "PIPEWIRE_RUNTIME_DIR", "DBUS_SESSION_BUS_ADDRESS"):
            if name in os.environ:
                settings[name] = os.environ[name]
        settings.update(audio_env)
        # Some sudo implementations ignore -E; pass the required variables explicitly.
        return ["sudo", *(["-n"] if noninteractive else []), "-E", "env",
                *(f"{name}={value}" for name, value in settings.items()),
                "qemu-system-x86_64"]
    if audio_env:
        return ["env", *(f"{name}={value}" for name, value in audio_env.items()), "qemu-system-x86_64"]
    return ["qemu-system-x86_64"]


def qemu_audio_drivers() -> set[str]:
    if qemu_use_sudo():
        # Let sudo use the terminal before any timeout or captured probe I/O.
        # Password entry must not consume the QEMU initialization deadline.
        try:
            subprocess.run(["sudo", "-v"], cwd=ROOT, check=True)
        except (OSError, subprocess.CalledProcessError) as error:
            raise SystemExit(f"Cannot authenticate sudo for QEMU audio detection: {error}") from error
    try:
        result = subprocess.run(qemu_prefix(noninteractive=True) + ["-audiodev", "help"], cwd=ROOT, capture_output=True,
                                text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise SystemExit(f"Cannot list QEMU audio backends: {error}") from error
    if result.returncode:
        raise SystemExit(f"Cannot list QEMU audio backends: {result.stderr.strip() or result.stdout.strip()}")
    return {line.strip() for line in (result.stdout + result.stderr).splitlines()
            if re.fullmatch(r"[a-z][a-z0-9_-]*", line.strip())}


def qemu_audio_candidates(drivers: set[str]) -> list[tuple[str, dict[str, str]]]:
    servers = []
    if env("PULSE_SERVER", ""):
        servers.append(os.environ["PULSE_SERVER"])
    runtime = Path(env("XDG_RUNTIME_DIR", "") or f"/run/user/{os.getuid()}")
    for path in (Path("/mnt/wslg/PulseServer"), runtime / "pulse/native"):
        try:
            if not path.is_socket():
                continue
        except OSError:
            continue
        server = "unix:" + str(path)
        if server not in servers:
            servers.append(server)

    candidates = []
    if "pa" in drivers:
        candidates.extend(("pa,server=" + server.replace(",", ",,"), {}) for server in servers)
        if not env("PULSE_SERVER", ""):
            candidates.append(("pa", {}))
    for driver in ("pipewire", "coreaudio", "dsound", "sndio"):
        if driver in drivers:
            candidates.append((driver, {}))
    if "sdl" in drivers:
        if env("SDL_AUDIODRIVER", "") in ("", "pulseaudio"):
            candidates.extend((SDL_AUDIO_BACKEND, {"SDL_AUDIODRIVER": "pulseaudio", "PULSE_SERVER": server})
                              for server in servers)
        candidates.append((SDL_AUDIO_BACKEND, {}))
    for driver in ("alsa", "oss"):
        if driver in drivers:
            candidates.append((driver, {}))
    return candidates


def stop_audio_probe(process: subprocess.Popen) -> None:
    # Probes may include sudo. Terminate the process group so a timed-out
    # connection cannot leave a detached QEMU holding a host audio device.
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        process.communicate(timeout=1)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        process.communicate()


def probe_qemu_audio(backend: str, audio_env: dict[str, str]) -> str | None:
    """Check output initialization without disks, guest NICs, recording or guest execution."""
    command = qemu_prefix({**audio_env, "LC_ALL": "C"}, noninteractive=True) + [
        "-machine", "q35", "-accel", "tcg", "-m", "64", "-nodefaults", "-display", "none",
        "-monitor", "none", "-serial", "none", "-nic", "none", "-S", "-qmp", "stdio",
        "-audiodev", backend + ",id=snd0", "-device", "ich9-intel-hda",
        "-device", qemu_hda_codec() + ",audiodev=snd0",
    ]
    requests = "\n".join(json.dumps({"execute": name, "id": name})
                         for name in ("qmp_capabilities", "query-status", "quit")) + "\n"
    # Isolate cleanup signals without creating a new session: sudo's cached
    # terminal authentication belongs to the session validated above.
    group_options = {"process_group": 0} if sys.version_info >= (3, 11) else {"preexec_fn": os.setpgrp}
    try:
        process = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, text=True, **group_options)
    except OSError as error:
        return str(error)
    try:
        output, errors = process.communicate(requests, timeout=5)
    except subprocess.TimeoutExpired:
        stop_audio_probe(process)
        return "audio initialization timed out after 5 seconds"
    except BaseException:
        stop_audio_probe(process)
        raise
    if process.returncode:
        return errors.strip() or f"QEMU exited with status {process.returncode}"

    # A successful QEMU exit does not imply a usable output: SDL/ALSA can
    # fail to open a voice while the VM continues running without sound.
    failure = re.search(r"(?im)^.*(?:using timer.based audio emulation|"
                        r"(?:audio|sdl|pulseaudio|pipewire|alsa|oss|coreaudio|dsound|sndio)"
                        r"[^\n]*(?:fail|could not|cannot|can't|error|not available|not found)).*$", errors)
    if failure:
        return failure.group(0).strip()
    for line in output.splitlines():
        try:
            message = json.loads(line)
        except ValueError:
            continue
        if (isinstance(message, dict) and message.get("id") == "query-status"
                and message.get("return", {}).get("running") is False):
            return None
    return "QEMU did not confirm paused audio-device initialization"


def auto_qemu_audio() -> tuple[str, dict[str, str]]:
    drivers = qemu_audio_drivers()
    failures = []
    for backend, audio_env in qemu_audio_candidates(drivers):
        reason = probe_qemu_audio(backend, audio_env)
        if reason is None:
            print(f"QEMU audio: selected {backend}", flush=True)
            if audio_env:
                print("QEMU audio environment: " + shlex.join(f"{key}={value}" for key, value in audio_env.items()),
                      flush=True)
            return backend, audio_env
        detail = reason.replace("\n", " ")[:500]
        failures.append(f"  {backend}: {detail}")
        print(f"QEMU audio: rejected {backend}: {detail}", file=sys.stderr, flush=True)
    details = "\n".join(failures) or "  No supported playback backend was found."
    raise SystemExit("No working QEMU audio output was found.\n" + details +
                     "\nSet AUDIO_BACKEND explicitly to override detection; AUDIO_BACKEND=none starts without sound.")


def qemu_cmd(*, audio_backend: str | None = None) -> str:
    debug_flag = "-s -S" if env_bool("DEBUG", "0") else ""
    backend = env("AUDIO_BACKEND", DEFAULT_AUDIO_BACKEND) if audio_backend is None else audio_backend
    backend, audio_env = auto_qemu_audio() if backend == "auto" else (backend, {})
    prefix = shlex.join(qemu_prefix(audio_env))
    kvm_flag = "--enable-kvm -cpu host" if env_bool("KVM", "1") else "-cpu max"
    image = shlex.quote(env("VDISK_IMAGE", "XJ380.img").replace(",", ",,"))
    if env_bool("USB_BOOT", "0"):
        storage = (
            f"-drive if=none,id=usbdisk,file={image},index=0,format=raw "
            "-device usb-storage,bus=xhci.0,port=3,drive=usbdisk,bootindex=0"
        )
    else:
        storage = (
            f"-drive if=none,id=harddisk,file={image},index=0,format=raw "
            "-device ahci,id=ahci -device ide-hd,bus=ahci.0,drive=harddisk,bootindex=0"
        )
    audio_device = env("AUDIO_DEVICE", "hda").lower()
    if audio_device == "hda":
        audio = f"-device ich9-intel-hda -device {qemu_hda_codec()},audiodev=snd0 "
    elif audio_device in ("sb16", "ac97"):
        model = "sb16" if audio_device == "sb16" else "AC97"
        audio = f"-device {model},audiodev=snd0 "
    else:
        raise ValueError("AUDIO_DEVICE must be hda, sb16 or ac97")
    return (
        f"{prefix} --display {env('DISPLAY_BACKEND', 'gtk')} -M q35 -bios OVMF.fd "
        f"-m 8192 -smp {env('SMP', '4')} {kvm_flag} -object rng-builtin,id=rng0 -device virtio-rng-pci,rng=rng0 -device qemu-xhci,id=xhci {storage} "
        "-boot strict=on "
        f"{env('USB_XHCI_DEVICES', '-device usb-kbd,bus=xhci.0,port=1 -device usb-mouse,bus=xhci.0,port=2')} "
        f"-serial file:serial.log -audiodev {shlex.quote(backend + ',id=snd0')} "
        f"{audio}"
        "-netdev user,id=net0,hostfwd=tcp::2323-:2323 -device e1000,netdev=net0 "
        f"{debug_flag} -monitor stdio"
    )


def run_qemu() -> None:
    # GTK relative mouse capture on native Wayland does not work reliably.
    if (env("DISPLAY_BACKEND", "gtk") == "gtk" and os.environ.get("WAYLAND_DISPLAY")
            and os.environ.get("DISPLAY") and "GDK_BACKEND" not in os.environ):
        os.environ["GDK_BACKEND"] = "x11"
    command = qemu_cmd()
    (ROOT / "serial.log").unlink(missing_ok=True)
    # Preserve the PATH and environment used by the probes; a login shell can
    # replace them before QEMU starts.
    run(shlex.split(command))


def clean() -> None:
    require_unlocked(ROOT)
    for rel in ("out", "XJ380.img", "serial.log", "kernel/build_config.h"):
        rm_rf(ROOT / rel)
    print("Removed build files.")


def root_sources() -> tuple[list[Path], list[Path], list[Path]]:
    """Collect first-party sources for `ninja format`/`ninja check`.

    Provider roots (kernel/driver/lib) were moved into the provider repository,
    while product roots (graphics/font) stay in this checkout.  Reading the
    manifest keeps formatting/linting aligned with the compiled source set.
    """
    config = load_provider_config()
    roots = [provider_path(str(item).strip("/")) for item in config.get("provider_roots", [])]
    roots.extend(ROOT / str(item).strip("/") for item in config.get("product_roots", []))
    c_files: list[Path] = []
    cpp_files: list[Path] = []
    h_files: list[Path] = []
    for base in roots:
        c_files.extend(base.rglob("*.c"))
        cpp_files.extend(base.rglob("*.cpp"))
    for base in (ROOT / "include", provider_path("include")):
        h_files.extend(base.rglob("*.h"))
        h_files.extend(base.rglob("*.hpp"))
    return sorted(c_files), sorted(cpp_files), sorted(h_files)


def format_sources() -> None:
    c_files, cpp_files, h_files = root_sources()
    for path in c_files + cpp_files + h_files:
        print(f"Formatting {path.relative_to(ROOT)}")
        run(["clang-format", "-i", str(path)])
    print("Formatted all the code ...")


def check_sources() -> None:
    c_files, cpp_files, h_files = root_sources()
    provider_include = f"-I./{provider_base()}/include"
    nodebug = env_bool("XJ380_NODEBUG_MODE", "0")
    optimized = nodebug or env_bool("XJ380_FINAL_RELEASE_MODE", "0")
    optimization_flag = "-O2" if optimized else "-O0"
    debug_flag = "" if nodebug else "-g"
    c_flags = (
        f"{optimization_flag} {debug_flag} -mno-red-zone -mstackrealign -nostdlib -ffreestanding -fno-builtin "
        "-m64 -fno-stack-protector -fno-exceptions -std=c11 -fshort-wchar -nostdinc "
        f"-mno-80387 -I./include {provider_include}"
    ).split()
    cpp_flags = (
        f"{optimization_flag} {debug_flag} -mno-red-zone -mstackrealign -nostdlib -ffreestanding -fno-builtin "
        "-m64 -fno-stack-protector -fno-exceptions -fno-rtti -std=gnu++17 -fshort-wchar "
        "-nostdinc -fno-use-cxa-atexit -fno-threadsafe-statics -mno-80387 "
        "-Wno-int-to-pointer-cast -Wno-macro-redefined -Wno-c11-extensions "
        "-Wno-c99-extensions -Wno-gnu-statement-expression-from-macro-expansion "
        f"-I./include {provider_include} -Wno-writable-strings -Wno-c++11-narrowing"
    ).split()
    for path in c_files:
        print(f"Checking C {path.relative_to(ROOT)}")
        run(["clang-tidy", str(path), "--", *c_flags])
    for path in h_files:
        print(f"Checking Header {path.relative_to(ROOT)}")
        run(["clang-tidy", str(path), "--", *c_flags])
    for path in cpp_files:
        print(f"Checking CPP {path.relative_to(ROOT)}")
        run(["clang-tidy", str(path), "--", *cpp_flags])
    print("Checked all the code ...")


def gen_clangd() -> None:
    templates = sorted(ROOT.rglob(".clangd_template"))
    for template in templates:
        out = template.with_name(".clangd")
        out.unlink(missing_ok=True)
    workspace = str(ROOT)
    for template in templates:
        out = template.with_name(".clangd")
        text = template.read_text(encoding="utf-8").replace("${workspaceFolder}", workspace)
        out.write_text("# Generated by Ninja build\n" + text, encoding="utf-8")
        print(f"\033[1;32m[Done]\033[0m {out.relative_to(ROOT)} was generated.")
    print("\033[1;32m[Done]\033[0m .clangd configurations was generated.\n")


def human_size(size: int) -> str:
    value = float(size)
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if value < 1024.0 or unit == "TB":
            return f"{value:.1f} {unit}" if unit != "B" else f"{int(value)} B"
        value /= 1024.0
    return f"{size} B"


def print_size_group(title: str, files: list[Path]) -> None:
    print(f"\n{title}")
    print("-" * 64)
    any_file = False
    for path in files:
        full = ROOT / path
        if not full.is_file():
            print(f"{path.as_posix():42} 未生成")
            continue
        any_file = True
        print(f"{path.as_posix():42} {human_size(full.stat().st_size):>12}")
    if not any_file:
        print("没有已生成的文件。")


def size_report() -> None:
    print("XJ380 构建产物大小")
    print("=" * 64)
    print_size_group("核心", [Path("out/kernel.krl"), Path("out/BOOTX64.efi")])
    print_size_group(
        "主要应用",
        [
            Path("out/shell.elf"),
            Path("out/fmanager.elf"),
            Path("out/ctrlmenu.elf"),
            Path("out/xarchive.elf"),
            Path("out/xjver.elf"),
            Path("out/elfrun.elf"),
            Path("out/launcher.elf"),
            Path("out/taskmgr.elf"),
            Path("out/filedlg.elf"),
            Path("out/installer.elf"),
            Path("out/calc.elf"),
            Path("out/texter.elf"),
            Path("out/alarmclock.elf"),
            Path("out/xphoton.elf"),
            Path("out/picturer.elf"),
            Path("out/gallery.elf"),
            Path("out/permission-demo.elf"),
            Path("out/browser-runtime.elf"),
            Path("out/httpget.elf"),
            Path("out/nut.elf"),
            Path("out/busyterm.elf"),
            Path("out/bcms-sp.elf"),
        ],
    )
    print_size_group("内核模块", [Path("out") / f"{name}.sys" for name in KERNEL_MODULES.MODULE_NAMES] + [Path("out/graphics.sys")])
    print_size_group(
        "StardustUI 示例",
        [Path("out/helloworld.elf"), Path("out/layout.elf"), Path("out/duckchat.elf")],
    )
    print_size_group(
        "镜像 / 安装介质",
        [
            Path("XJ380.img"),
            Path("XJ380.vmdk"),
            Path("XJ380-installer.iso"),
            Path("out/system-payload.pak"),
            Path("out/installer-root.pak"),
        ],
    )


def find_tool(names: list[str]) -> str | None:
    extra_paths = [
        Path("/usr/sbin"),
        Path("/sbin"),
        Path("/usr/local/sbin"),
        Path.home() / ".cargo/bin",
        Path.home() / ".local/bin",
        Path("/snap/bin"),
        Path("/home/leon/.rustup/toolchains/stable-x86_64-unknown-linux-gnu/bin"),
    ]
    for name in names:
        found = shutil.which(name)
        if found:
            return found
        for base in extra_paths:
            candidate = base / name
            if candidate.exists() and os.access(candidate, os.X_OK):
                return str(candidate)
    return None


def env_tool(name: str, default: str) -> str:
    value = env(name, default).strip()
    if not value:
        return default
    return value.split()[0]


def check_required_tool(
    missing: list[tuple[str, str, str]],
    display: str,
    aliases: list[str],
    purpose: str,
    hint: str,
) -> str | None:
    found = find_tool(aliases)
    if found:
        print(f"[OK]   {display:28} {found}")
        return found

    print(f"[缺失] {display:28} {purpose}")
    missing.append((display, purpose, hint))
    return None


def find_browser_builtins(clang: str | None = None) -> tuple[str | None, str]:
    override = os.environ.get("BROWSER_BUILTINS")
    if override:
        if Path(override).is_file():
            return override, "BROWSER_BUILTINS"
        return None, f"BROWSER_BUILTINS points to a missing file: {override}"

    filename = "libclang_rt.builtins-x86_64.a"
    clang_bin = clang or find_tool(["clang"])
    if clang_bin:
        # Ask the selected driver first instead of assuming its installation layout.
        library = capture([clang_bin, "--rtlib=compiler-rt", "--print-libgcc-file-name"])
        candidate = Path(library)
        if candidate.name == filename and candidate.is_file():
            return str(candidate), "clang compiler-rt runtime"

        runtime_dir = capture([clang_bin, "--print-runtime-dir"])
        candidate = Path(runtime_dir) / filename
        if runtime_dir and candidate.is_file():
            return str(candidate), "clang runtime dir"

        resource_dir = capture([clang_bin, "--print-resource-dir"])
        candidate = Path(resource_dir) / "lib/linux" / filename
        if resource_dir and candidate.is_file():
            return str(candidate), "clang resource dir"

    # Debian/Ubuntu may install runtimes only below a versioned LLVM prefix.
    # Explicit path segments also follow version-directory symlinks.
    for pattern in ("/usr/lib/clang/*/lib/linux", "/usr/lib/llvm-*/lib/clang/*/lib/linux"):
        matches = sorted(path for path in glob.glob(f"{pattern}/{filename}") if Path(path).is_file())
        if matches:
            return matches[-1], pattern

    return None, f"{filename} not found; install libclang-rt-dev or set BROWSER_BUILTINS"


def check_tools() -> None:
    filesystem = vdisk_filesystem()
    missing: list[tuple[str, str, str]] = []
    prefix = env("COMPILER_PREFIX", "")
    print("XJ380 Ninja 构建工具检查")
    print("=" * 64)

    clang = check_required_tool(missing, "clang", [env_tool("CC", prefix + "clang"), "clang"],
                                "编译内核 C/ASM 和部分模块", "sudo apt install clang")
    check_required_tool(missing, "clang++", [env_tool("CPP", prefix + "clang++"), "clang++"],
                        "编译内核 C++ 和模块", "sudo apt install clang")
    check_required_tool(missing, "g++", [env_tool("CXX", "g++"), "g++"], "编译用户态 C++ 和浏览器 hosted 对象",
                        "sudo apt install g++")
    check_required_tool(missing, "ld", [env_tool("LD", prefix + "ld"), "ld"], "链接内核和用户态 ELF",
                        "sudo apt install binutils")
    check_required_tool(missing, "ld.lld", ["ld.lld", "lld"], "提供 LLVM lld 链接器，避免 CI/本地缺 lld 后分散失败",
                        "sudo apt install lld")
    check_required_tool(missing, "objcopy", [env_tool("OBJC", prefix + "objcopy"), "objcopy"],
                        "打包内置二进制资源", "sudo apt install binutils")
    check_required_tool(missing, "nasm", [env_tool("NASM", prefix + "nasm"), "nasm"], "编译 NASM 汇编",
                        "sudo apt install nasm")
    check_required_tool(missing, "zstd", ["zstd"], "解压锁定的 XBPS 运行时包",
                        "sudo apt install zstd")
    check_required_tool(missing, "dpkg-deb", ["dpkg-deb"], "读取锁定的 glibc DEB 运行时包",
                        "sudo apt install dpkg")
    rustc = check_required_tool(missing, "rustc", [env_tool("RUSTC", "rustc"), "rustc"],
                                "编译 Rust no_std 用户态应用", "rustup toolchain install stable")
    check_required_tool(missing, "x86_64-w64-mingw32-gcc", ["x86_64-w64-mingw32-gcc"], "编译 UEFI bootloader",
                        "sudo apt install gcc-mingw-w64-x86-64")
    check_required_tool(missing, "python3", ["python3"], "生成 Ninja 和打包 installer payload",
                        "sudo apt install python3")
    check_required_tool(missing, "ninja", ["ninja", "ninja-build"], "执行 Ninja 构建",
                        "sudo apt install ninja-build")
    check_required_tool(missing, "mcopy", ["mcopy"], "写入 FAT 磁盘镜像", "sudo apt install mtools")
    check_required_tool(missing, "sgdisk", ["sgdisk"], "创建 GPT/EFI 分区", "sudo apt install gdisk")
    check_required_tool(missing, "mkfs.vfat", ["mkfs.vfat"], "格式化 FAT32 EFI 分区",
                        "sudo apt install dosfstools")
    if filesystem == "ext4":
        check_required_tool(missing, "mke2fs", ["mke2fs"], "创建并填充 ext4 系统分区", "sudo apt install e2fsprogs")
        check_required_tool(missing, "e2fsck", ["e2fsck"], "校验 ext4 系统分区", "sudo apt install e2fsprogs")
        check_required_tool(missing, "debugfs", ["debugfs"], "核对 ext4 根分区内核与引导绑定", "sudo apt install e2fsprogs")
    check_required_tool(missing, "qemu-system-x86_64", ["qemu-system-x86_64"], "运行 XJ380 / installer",
                        "sudo apt install qemu-system-x86")
    check_required_tool(missing, "qemu-img", ["qemu-img"], "生成 VMDK 镜像", "sudo apt install qemu-utils")
    check_required_tool(missing, "xorriso", ["xorriso"], "生成 UEFI 安装 ISO", "sudo apt install xorriso")

    if rustc:
        rust_target = env("RUST_TARGET", "x86_64-unknown-none")
        libdir = capture([rustc, "--print", "target-libdir", "--target", rust_target])
        rust_libs_ok = False
        if libdir:
            rust_libs_ok = bool(list(Path(libdir).glob("libcore-*.rlib"))) and bool(
                list(Path(libdir).glob("libcompiler_builtins-*.rlib"))
            )
        if rust_libs_ok:
            print(f"[OK]   rust target {rust_target:14} {libdir}")
        else:
            print(f"[缺失] rust target {rust_target:14} 编译 Rust no_std 用户态应用需要该目标")
            missing.append((f"rust target {rust_target}", "缺少 libcore/libcompiler_builtins",
                            f"rustup target add {rust_target}"))

    builtins, builtins_source = find_browser_builtins(clang)
    if builtins:
        print(f"[OK]   libclang_rt.builtins       {builtins} ({builtins_source})")
    else:
        print(f"[缺失] libclang_rt.builtins       浏览器/httpget/nut 链接需要 compiler-rt builtins")
        missing.append(("libclang_rt.builtins-x86_64.a", builtins_source,
                        "sudo apt install clang libclang-rt-dev；或设置 "
                        "BROWSER_BUILTINS=/path/to/libclang_rt.builtins-x86_64.a"))

    if missing:
        print("\n缺失工具和建议安装命令：")
        for display, purpose, hint in missing:
            print(f"- {display}: {purpose}；建议：{hint}")
        raise SystemExit(1)

    print("\n所有关键工具都已找到。")


def graph() -> None:
    ninja = find_tool(["ninja", "ninja-build"])
    if not ninja:
        print("缺少 ninja，无法输出构建图。建议：sudo apt install ninja-build", file=sys.stderr)
        raise SystemExit(1)

    out_dir = ROOT / "out"
    out_dir.mkdir(parents=True, exist_ok=True)
    dot_path = out_dir / "build-graph.dot"
    targets = env("NINJA_GRAPH_TARGETS", "all vdisk installer.iso").split()
    with dot_path.open("w", encoding="utf-8") as f:
        subprocess.run([ninja, "-t", "graph", *targets], cwd=str(ROOT), stdout=f, check=True)

    print(f"已输出 Ninja 构建图: {dot_path.relative_to(ROOT)}")
    dot = find_tool(["dot"])
    if dot:
        svg_path = out_dir / "build-graph.svg"
        subprocess.run([dot, "-Tsvg", str(dot_path), "-o", str(svg_path)], cwd=str(ROOT), check=True)
        print(f"已输出 SVG 构建图: {svg_path.relative_to(ROOT)}")
    else:
        print("未找到 graphviz dot，跳过 SVG。需要 SVG 可安装：sudo apt install graphviz")


def browser_builtins() -> None:
    builtins, reason = find_browser_builtins()
    if builtins:
        print(builtins)
        return

    print(f"Cannot find libclang_rt.builtins-x86_64.a: {reason}", file=sys.stderr)
    raise SystemExit(1)


def main() -> None:
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser()
    parser.add_argument("command")
    parser.add_argument("--fs", type=str.lower, choices=("fat32", "ext4"),
                        help="system filesystem for vdisk/complete (or VDISK_FS; default: ext4 with FAT32 ESP)")
    parser.add_argument("--image", type=Path, help="output for vdisk/complete (or VDISK_IMAGE)")
    parser.add_argument("--installer-fs", choices=("ext4",),
                        help="filesystem for installer-system-stage (or INSTALLER_FS)")
    args = parser.parse_args()
    if (args.fs or args.image) and args.command not in ("vdisk", "complete"):
        parser.error("--fs and --image apply only to vdisk and complete")
    if args.installer_fs and args.command != "installer-system-stage":
        parser.error("--installer-fs applies only to installer-system-stage")

    commands = {
        "prepare": prepare,
        "installer-prepare": installer_prepare,
        "stage-selfhost-user": lambda: stage_selfhost_user(Path(env("VDISK_ROOT", f"/tmp/xj380-vdisk-{os.getuid()}/XJ380"))),
        "stage-linux-compat": lambda: stage_linux_runtime(Path(env("VDISK_ROOT", f"/tmp/xj380-vdisk-{os.getuid()}/XJ380"))),
        "vdisk": lambda: vdisk(complete=False, filesystem=args.fs, image_path=args.image),
        "complete": lambda: vdisk(complete=True, filesystem=args.fs, image_path=args.image),
        "gtavc-image": build_gtavc_image,
        "vscode": vscode,
        "firefox-fetch": lambda: firefox("firefox-fetch"),
        "firefox-image": lambda: firefox("firefox-image"),
        "firefox": lambda: firefox("firefox"),
        "qq-fetch": lambda: qq("qq-fetch"),
        "qq-image": lambda: qq("qq-image"),
        "qq": lambda: qq("qq"),
        "wine-fetch": lambda: wine("wine-fetch"),
        "wine-image": lambda: wine("wine-image"),
        "wine": lambda: wine("wine"),
        "wine-installer-iso": lambda: wine("wine-installer-iso"),
        "portable-usb": portable_usb,
        "installer-system-stage": lambda: installer_system_stage(filesystem=args.installer_fs),
        "installer-root-stage": installer_root_stage,
        "installer-iso": installer_iso,
        "vmdk": vmdk,
        "run": run_qemu,
        "clean": clean,
        "format": format_sources,
        "check": check_sources,
        "gen-clangd": gen_clangd,
        "size": size_report,
        "check-tools": check_tools,
        "graph": graph,
        "browser-builtins": browser_builtins,
    }
    try:
        commands[args.command]()
    except KeyError:
        parser.error(f"unknown command: {args.command}")


if __name__ == "__main__":
    main()
