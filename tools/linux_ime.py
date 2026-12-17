# SPDX-License-Identifier: Apache-2.0
"""GTK 3 input modules for the two opt-in Linux desktop test images."""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import tarfile
import tempfile

try:
    from tools import terminal_runtime as terminal
    from tools.elf_runtime import Elf, GuestRoot, validate_closure
except ModuleNotFoundError:
    import terminal_runtime as terminal
    from elf_runtime import Elf, GuestRoot, validate_closure

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "user/linux_gui/im-xj380.c"
UTF8 = ROOT / "user/xapi/include/ime_utf8.h"
INPUTS = (Path(__file__), SOURCE, UTF8)
SDK = ROOT / "out/linux-ime/sdk/usr"
GTK = "usr/lib/gtk-3.0/3.0.0"
XJ380 = GTK + "/immodules/im-xj380.so"
WAYLAND = GTK + "/immodules/im-wayland.so"
CACHE = GTK + "/immodules.cache"
MANIFEST = "system/licenses/linux-ime/MANIFEST.json"
WAYLAND_SHA256 = "46b3b3fbadfea3e919ca58ea76e6bebf8a732ad851958946286952910268aacc"
WAYLAND_NEEDED = ("libgtk-3.so.0", "libgdk-3.so.0", "libglib-2.0.so.0", "libgobject-2.0.so.0",
                  "libpango-1.0.so.0", "libwayland-client.so.0", "libc.so.6")
XJ380_LIBS = ("libgtk-3.so.0", "libgdk-3.so.0", "libX11.so.6", "libgobject-2.0.so.0",
              "libglib-2.0.so.0", "libc.so.6")

# GTK 3 prepends modules while reading this file, then picks the first equal
# locale match compatible with the display. Wayland requires text-input-v3.
MODULE_CACHE = f'''# GTK+ Input Method Modules file
"/{XJ380}"
"xj380" "XJ380" "" "" "*"

"/{WAYLAND}"
"wayland" "Wayland" "gtk30" "/usr/share/locale" "*"

'''.encode()


def gtk_cflags() -> list[str]:
    if shutil.which("pkg-config"):
        result = subprocess.run(["pkg-config", "--cflags", "gtk+-3.0"], capture_output=True, text=True)
        if result.returncode == 0:
            return shlex.split(result.stdout)
    # The optional unpacked development headers need no host GTK libraries.
    if not (SDK / "include/gtk-3.0/gtk/gtk.h").is_file():
        raise FileNotFoundError("GTK 3 development headers required (pkg-config gtk+-3.0 or out/linux-ime/sdk/usr)")
    headers = ("", "gtk-3.0", "glib-2.0", "pango-1.0", "harfbuzz", "freetype2", "cairo",
               "gdk-pixbuf-2.0", "atk-1.0", "fribidi", "pixman-1", "libpng16")
    return [f"-I{SDK / 'include' / name}" for name in headers] + [f"-I{SDK}/lib/x86_64-linux-gnu/glib-2.0/include"]


def build_module(root: Path) -> bytes:
    # Absolute guest paths to SONAME-bearing providers prevent the linker
    # from falling back to a missing library's host counterpart.
    guest = GuestRoot(root)
    libraries = []
    for name in XJ380_LIBS:
        _, path = guest.resolve("/usr/lib/" + name)
        provider = Elf.read(path)
        if not provider or provider.soname != name:
            raise ValueError("unexpected guest IM library: " + name)
        libraries.append(path)
    with tempfile.TemporaryDirectory(prefix="xj380-linux-ime-") as folder:
        module = Path(folder) / "im-xj380.so"
        subprocess.run(["cc", "-std=c11", "-fPIC", "-shared", "-nostdlib", "-Wl,-z,defs",
                        "-fno-stack-protector", "-Wl,--as-needed", *gtk_cflags(), "-include", "stdbool.h",
                        "-iquote", UTF8.parent, SOURCE, *libraries, "-o", module], check=True)
        data = module.read_bytes()
        elf = Elf(data)
        if (elf.interpreter or elf.rpath or elf.runpath or not set(elf.needed) <= set(XJ380_LIBS)
                or "libgtk-3.so.0" not in elf.needed):
            raise ValueError("unexpected XJ380 IM module linkage")
        return data


def wayland_module(cache: Path, package: dict) -> bytes:
    # The reviewed GTK package includes other independent IM plug-ins. Use
    # only its unchanged LGPL Wayland module and the existing GTK notices.
    archive = cache / package["archive"]
    if (package["name"] != "gtk+3" or package["license_choice"] != "LGPL-2.1-or-later"
            or archive.is_symlink() or not archive.is_file() or terminal.digest(archive) != package["sha256"]):
        raise ValueError("missing, damaged or unreviewed GTK input module package")
    data = None
    with subprocess.Popen(terminal.package_command(package, archive), stdout=subprocess.PIPE) as process:
        with tarfile.open(fileobj=process.stdout, mode="r|") as members:
            for member in members:
                if member.name.removeprefix("./") != WAYLAND:
                    continue
                if data is not None or not member.isfile() or not 0 < member.size < 1024 * 1024:
                    raise ValueError("invalid GTK Wayland input module member")
                data = members.extractfile(member).read()
        if process.wait():
            raise ValueError("cannot unpack GTK input module package")
    if not data or hashlib.sha256(data).hexdigest() != WAYLAND_SHA256 or tuple(Elf(data).needed) != WAYLAND_NEEDED:
        raise ValueError("GTK Wayland input module differs from the reviewed binary")
    return data


def stage(root: Path, cache: Path, lock: dict) -> None:
    package = next(p for p in lock["packages"] if p["name"] == "gtk+3")
    files = {WAYLAND: wayland_module(cache, package), XJ380: build_module(root), CACHE: MODULE_CACHE}
    for name, data in files.items():
        terminal.replace_file(root, name, data, 0o644 if name == CACHE else 0o755)
    closure = validate_closure(root, ["/" + XJ380, "/" + WAYLAND], terminal.library_search(terminal.load_lock()))
    manifest = {"schema": 1, "release_image_inclusion": False, "native_os_linkage": False,
                "gtk_package": package, "closure": closure,
                "inputs": {path.name: terminal.digest(path) for path in INPUTS},
                "files": {"/" + name: hashlib.sha256(data).hexdigest() for name, data in files.items()}}
    terminal.replace_file(root, MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)
