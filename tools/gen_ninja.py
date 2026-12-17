#!/usr/bin/env python3
"""Generate the Python-backed Ninja graph for XJ380.

This file is intentionally more explicit than a normal packaged build project:
XJ380 is freestanding, mixes kernel/user/kmod/browser/Rust outputs, and needs
stable staged artifact names under out/.  Keep build behavior in this generator
instead of hand-editing build.ninja, because build.ninja is regenerated.
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

if __name__ == "__main__":
    sys.dont_write_bytecode = True

try:
    from tools.build_guard import require_unlocked
except ModuleNotFoundError:
    from build_guard import require_unlocked

try:
    from tools.gen_i18n import translation_files
except ModuleNotFoundError:
    from gen_i18n import translation_files


ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build.ninja"
KERNEL_PROVIDER_CONFIG = ROOT / "tools/kernel_provider.json"

# Keep generated Ninja output easy to scan with colored progress labels.
LOG_RESET = "\033[0m"
LOG_COLORS = {
    "ASM": "\033[1;35m",
    "BOOT": "\033[1;35m",
    "CC": "\033[1;32m",
    "CHECK": "\033[1;34m",
    "CLEAN": "\033[1;31m",
    "CP": "\033[1;34m",
    "CXX": "\033[1;36m",
    "FETCH": "\033[1;34m",
    "FIND": "\033[1;34m",
    "FMT": "\033[1;34m",
    "GEN": "\033[1;35m",
    "GRAPH": "\033[1;34m",
    "HOSTLD": "\033[1;33m",
    "ISO": "\033[1;35m",
    "LD": "\033[1;33m",
    "OBJCOPY": "\033[1;35m",
    "PREP": "\033[1;34m",
    "RUN": "\033[1;32m",
    "RUST": "\033[1;32m",
    "SIZE": "\033[1;34m",
    "STAGE": "\033[1;34m",
    "VDISK": "\033[1;35m",
    "VSCODE": "\033[1;35m",
    "WINE": "\033[1;35m",
    "FIREFOX": "\033[1;35m",
    "QQ": "\033[1;35m",
    "VMDK": "\033[1;35m",
}


def log_label(tag: str) -> str:
    """Return the colored `[TAG]` prefix used in Ninja descriptions."""
    return f"{LOG_COLORS[tag]}[{tag}]{LOG_RESET}"


def log_desc(tag: str, text: str = "") -> str:
    """Keep generated Ninja descriptions short but visually grouped."""
    return log_label(tag) if not text else f"{log_label(tag)} {text}"



def rel(path: Path | str) -> str:
    """Return a repository-relative path when the path lives under ROOT.

    Generated build files should be portable between Windows paths, WSL paths,
    and checked-out copies, so normal project inputs are emitted relative to the
    repository.  Absolute paths are kept only for external toolchain artifacts
    such as Rust sysroot libraries.
    """
    p = Path(path)
    if p.is_absolute():
        try:
            p = p.relative_to(ROOT)
        except ValueError:
            return p.as_posix()
    return p.as_posix()


def esc(path: str) -> str:
    """Escape characters that Ninja treats as syntax inside paths.

    Ninja uses `:` after output lists and `$` for continuations/variables, so
    Windows drive letters, spaces, and literal dollars must be escaped before a
    path can appear in a build edge.
    """
    return path.replace("$", "$$").replace(":", "$:").replace(" ", "$ ")


def paths(items: list[Path | str]) -> str:
    """Format a path list for a Ninja build edge.

    Callers pass raw Path/string objects; this helper centralizes the relpath
    conversion and Ninja escaping so every edge follows the same output style.
    """
    return " ".join(esc(rel(item)) for item in items)


def cmd_output(command: list[str]) -> str:
    """Run a small discovery command; missing tools produce an empty value.

    The generator should still be inspectable when optional host tools are not
    installed.  Hard requirements, such as the Rust target libraries, validate
    their own result after calling this helper.
    """
    try:
        return subprocess.check_output(command, cwd=str(ROOT), text=True, stderr=subprocess.DEVNULL).strip()
    except (FileNotFoundError, subprocess.CalledProcessError):
        return ""


def find_executable(names: list[str], extra_paths: list[Path] | None = None) -> str:
    """Find a tool while honoring common non-PATH locations used on WSL/Linux.

    Environment variables still win before this function is called.  The extra
    paths cover common Rust installations where `rustc` exists but the shell
    PATH inside the build environment has not been fully initialized.
    """
    extra_paths = extra_paths or []
    for name in names:
        found = shutil.which(name)
        if found:
            return found
        for base in extra_paths:
            candidate = base / name
            if candidate.exists() and os.access(candidate, os.X_OK):
                return str(candidate)
    return names[0] if names else ""


def find_rustc() -> str:
    """Resolve the Rust compiler used by no_std userland Rust apps."""
    override = os.environ.get("RUSTC")
    if override:
        return override
    return find_executable(
        ["rustc"],
        [
            Path.home() / ".cargo/bin",
            Path("/snap/bin"),
            Path("/home/leon/.rustup/toolchains/stable-x86_64-unknown-linux-gnu/bin"),
        ],
    )


def rust_target_libs(rustc: str, target: str) -> list[Path]:
    """Resolve libcore/compiler_builtins for no_std Rust user apps at gen time."""
    if not rustc:
        raise SystemExit("缺少 Rust 编译器：请安装 rustup/rustc，或设置 RUSTC=/path/to/rustc")
    libdir = cmd_output([rustc, "--print", "target-libdir", "--target", target])
    if not libdir:
        raise SystemExit(
            f"无法查询 Rust 目标库目录：{target}\n"
            f"请先运行：rustup target add {target}\n"
            "如果已经安装，请确认 RUSTC 指向同一个 rustup 工具链，然后运行：ninja reconfigure"
        )
    libs: list[Path] = []
    missing: list[str] = []
    for pattern in ("libcore-*.rlib", "libcompiler_builtins-*.rlib"):
        matches = sorted(Path(libdir).glob(pattern))
        if matches:
            libs.append(matches[-1])
        else:
            missing.append(pattern)
    if missing:
        raise SystemExit(
            f"Rust 目标库不完整：{target}\n"
            f"缺少：{', '.join(missing)}\n"
            f"目标库目录：{libdir}\n"
            f"请运行：rustup target add {target}\n"
            "然后运行：ninja reconfigure"
        )
    return libs


def nodebug_mode() -> bool:
    """Return whether this build should omit compiler debug information."""
    return os.environ.get("XJ380_NODEBUG_MODE") == "1"


def optimized_build() -> bool:
    """Return whether a release mode should force optimization level 2."""
    return nodebug_mode() or os.environ.get("XJ380_FINAL_RELEASE_MODE") == "1"


def opt_level() -> str:
    """Resolve the selected C/C++ and Rust optimization level."""
    return "2" if optimized_build() else os.environ.get("OPT_LEVEL", "2")


def opt_flag() -> str:
    """Translate the selected optimization level into a compiler flag."""
    return "-O" + opt_level()


def debug_flag() -> str:
    """Return the compiler debug flag selected by the build mode."""
    return "" if nodebug_mode() else "-g"


def rust_debug_flags() -> str:
    """Return the rustc debug-info setting selected by the build mode."""
    return "-C debuginfo=0" if nodebug_mode() else "-C debuginfo=2"


def mode_opt_flag() -> str:
    """Add optimization to targets that otherwise use the compiler default."""
    return "-O2" if optimized_build() else ""


def host_opt_flag() -> str:
    """Preserve host-tool defaults unless a release mode is explicitly enabled."""
    return "-O2" if optimized_build() else "-O0"


def rust_opt_flag() -> str:
    """Translate OPT_LEVEL into the rustc optimization flag family."""
    return "-C opt-level=" + opt_level()


def c_diagnostic_color_flag() -> str:
    """Keep compiler color enabled unless the environment overrides it."""
    return os.environ.get("DIAGNOSTICS_COLOR", "-fdiagnostics-color=always")


def rust_diagnostic_color_flag() -> str:
    """Keep rustc color enabled unless the environment overrides it."""
    return os.environ.get("RUST_DIAGNOSTICS_COLOR", "--color always")


def find_files(base: str, suffixes: tuple[str, ...], *, max_depth: int | None = None) -> list[Path]:
    """Collect files with deterministic sorted output.

    The optional depth cap is used for vendored libraries where only the first
    layer belongs to the existing build contract.  Sorting keeps regenerated
    build.ninja diffs stable when filesystems enumerate entries differently.
    """
    root = ROOT / base
    if not root.exists():
        return []
    out: list[Path] = []
    for path in root.rglob("*"):
        if not path.is_file() or path.suffix not in suffixes:
            continue
        if max_depth is not None:
            try:
                depth = len(path.relative_to(root).parts)
            except ValueError:
                continue
            if depth > max_depth:
                continue
        out.append(path)
    return sorted(out)


def load_kernel_provider_config() -> dict[str, object]:
    try:
        config = json.loads(KERNEL_PROVIDER_CONFIG.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise SystemExit(f"cannot load tools/kernel_provider.json: {error}") from error
    if config.get("schema") != 1:
        raise SystemExit("unsupported OpenXJ380 provider schema")
    return config


def collect_openxj380_sources() -> tuple[list[Path], list[Path], list[Path], list[Path]]:
    config = load_kernel_provider_config()
    provider_base = str(config.get("provider_base", "OpenXJ380")).strip("/")
    provider_roots = config.get("provider_roots")
    provider_excludes = config.get("provider_excludes")
    local_overrides = config.get("local_overrides")
    if not isinstance(provider_roots, list) or not all(isinstance(item, str) for item in provider_roots):
        raise SystemExit("kernel provider_roots must be a string list")
    if not isinstance(provider_excludes, list) or not all(isinstance(item, str) for item in provider_excludes):
        raise SystemExit("kernel provider_excludes must be a string list")
    if not isinstance(local_overrides, list) or not all(isinstance(item, str) for item in local_overrides):
        raise SystemExit("kernel local_overrides must be a string list")

    excluded_files: set[str] = set()
    excluded_prefixes: list[str] = []
    for item in provider_excludes:
        provider_path = f"{provider_base}/{item.strip('/')}"
        if (ROOT / provider_path).is_dir() or item.endswith("/"):
            excluded_prefixes.append(provider_path.rstrip("/") + "/")
        else:
            excluded_files.add(provider_path)

    sources: dict[str, list[Path]] = {suffix: [] for suffix in (".asm", ".S", ".c", ".cpp")}
    for provider_root in provider_roots:
        for suffix in sources:
            for source in find_files(f"{provider_base}/{provider_root}", (suffix,)):
                relative = source.relative_to(ROOT).as_posix()
                if relative in excluded_files or any(relative.startswith(prefix) for prefix in excluded_prefixes):
                    continue
                sources[suffix].append(source)
    for override in local_overrides:
        source = ROOT / override
        if not source.is_file() or source.suffix not in sources:
            raise SystemExit(f"invalid kernel provider override: {override}")
        sources[source.suffix].append(source)
    return tuple(sorted(sources[suffix]) for suffix in (".asm", ".S", ".c", ".cpp"))


def collect_graphics_module_sources() -> list[Path]:
    config = load_kernel_provider_config()
    product_roots = config.get("product_roots")
    product_sources = config.get("product_sources")
    if not isinstance(product_roots, list) or not all(isinstance(item, str) for item in product_roots):
        raise SystemExit("kernel product_roots must be a string list")
    if not isinstance(product_sources, list) or not all(isinstance(item, str) for item in product_sources):
        raise SystemExit("kernel product_sources must be a string list")
    sources: list[Path] = []
    for product_root in product_roots:
        sources.extend(find_files(product_root, (".cpp",)))
    for item in product_sources:
        source = ROOT / item
        if not source.is_file() or source.suffix != ".cpp":
            raise SystemExit(f"invalid graphics module source: {item}")
        sources.append(source)
    return sorted(set(sources))


def headers(*bases: str) -> list[Path]:
    """Collect headers for implicit dependencies on generated object edges.

    These broad lists make initial dependency tracking conservative before
    compiler depfiles take over for subsequent builds.
    """
    out: list[Path] = []
    for base in bases:
        out.extend(find_files(base, (".h", ".hpp")))
    return sorted(out)


# Tiny writer for the subset of Ninja syntax this repository needs.
# It deliberately keeps commands as shell strings because the OS build still has
# many freestanding/linker steps that are clearer as explicit command lines.
class Ninja:
    def __init__(self) -> None:
        self.lines: list[str] = []
        self.default_order_only: list[Path | str] = []

    def line(self, text: str = "") -> None:
        self.lines.append(text)

    def comment(self, text: str) -> None:
        self.line(f"# {text}")

    def var(self, name: str, value: str) -> None:
        self.line(f"{name} = {value}")

    def var_list(self, name: str, values: list[Path | str]) -> None:
        """Emit long source lists over multiple Ninja lines."""
        escaped_values = [esc(rel(value)) for value in values]
        if not escaped_values:
            self.line(f"{name} =")
            return
        if len(escaped_values) == 1:
            self.var(name, escaped_values[0])
            return
        self.line(f"{name} = {escaped_values[0]} $")
        for value in escaped_values[1:-1]:
            self.line(f"  {value} $")
        self.line(f"  {escaped_values[-1]}")

    def rule(
        self,
        name: str,
        command: str,
        description: str | None = None,
        *,
        depfile: str | None = None,
        generator: bool = False,
        restat: bool = False,
    ) -> None:
        """Emit one Ninja rule and optional GCC-style depfile metadata."""
        self.line(f"rule {name}")
        self.line(f"  command = {command}")
        if description:
            self.line(f"  description = {description}")
        if depfile:
            self.line(f"  depfile = {depfile}")
            self.line("  deps = gcc")
        if generator:
            self.line("  generator = 1")
        if restat:
            self.line("  restat = 1")
        self.line()

    def build(
        self,
        outputs: list[Path | str] | Path | str,
        rule: str,
        inputs: list[Path | str] | Path | str | None = None,
        *,
        implicit: list[Path | str] | None = None,
        order_only: list[Path | str] | None = None,
        variables: dict[str, str] | None = None,
        use_default_order_only: bool = True,
    ) -> None:
        """Emit one Ninja build edge.

        `implicit` inputs appear after `|` and affect rebuild decisions without
        being passed to the command.  `order_only` inputs appear after `||` and
        enforce sequencing without making the output dirty when they change.
        Single values and lists are both accepted so call sites stay readable.
        """
        outs = [outputs] if isinstance(outputs, (str, Path)) else outputs
        ins: list[Path | str] = []
        if inputs is not None:
            ins = [inputs] if isinstance(inputs, (str, Path)) else inputs
        line = f"build {paths(list(outs))}: {rule}"
        if ins:
            line += f" {paths(ins)}"
        if implicit:
            line += f" | {paths(implicit)}"
        effective_order_only: list[Path | str] = []
        if use_default_order_only:
            effective_order_only.extend(self.default_order_only)
        if order_only:
            effective_order_only.extend(order_only)
        if effective_order_only:
            line += f" || {paths(effective_order_only)}"
        self.line(line)
        if variables:
            for key, value in variables.items():
                self.line(f"  {key} = {value}")
        self.line()


NATIVE_I18N_SOURCES = {
    "special/xinstaller.cpp", "graphics/permissions.cpp", "graphics/desktop.cpp",
    "driver/ps2/mouse.cpp", "graphics/window/windowm.cpp",
    "kernel/settings_change_notice.cpp", "kernel/screen_capture_notice.cpp",
}


def root_objects(
    n: Ninja,
    nasm_files: list[Path],
    asm_files: list[Path],
    c_files: list[Path],
    cpp_files: list[Path],
) -> list[Path]:
    """Emit kernel/root object build edges and return their object paths."""
    # Root objects use the same source lists emitted in the generated FILES
    # section, so the readable list and the real build graph cannot drift.
    n.comment("ROOT OBJECTS - OpenXJ380 kernel, built-in drivers, lib, and optional built-in xhci")
    config = Path("kernel/build_config.h")
    settings = Path("OpenXJ380/kernel/build_settings.h")
    objs: list[Path] = []
    for src in nasm_files:
        obj = Path("out") / src.relative_to(ROOT).with_suffix(".o")
        n.build(obj, "nasm", src, implicit=[settings, config])
        objs.append(obj)
    for src in asm_files:
        obj = Path("out") / src.relative_to(ROOT).with_suffix(".o")
        n.build(obj, "root_as", src, implicit=[settings, config])
        objs.append(obj)
    for src in c_files:
        obj = Path("out") / src.relative_to(ROOT).with_suffix(".o")
        acpi_flags = {"c_flags": "$C_FLAGS $UACPI_FLAGS"} if src.parent.as_posix().endswith(("/third_party/uacpi/source", "/driver/acpi")) else None
        n.build(obj, "root_cc", src, implicit=[settings, config], variables=acpi_flags)
        objs.append(obj)
    for src in cpp_files:
        obj = Path("out") / src.relative_to(ROOT).with_suffix(".o")
        rule = "special_cxx" if src.relative_to(ROOT).parts[0] == "special" else "root_cxx"
        auth_flags = {"cpp_flags": "$CPP_FLAGS -I./OpenXJ380/include/auth_compat -I./third_party/mbedtls-src/include -DMBEDTLS_CONFIG_FILE='\"user/auth_mbedtls_config.h\"'"} if src.name == "auth_crypto.cpp" else None
        if src.parent.as_posix().endswith("/driver/acpi"):
            auth_flags = {"cpp_flags": "$CPP_FLAGS $UACPI_FLAGS"}
        implicit = [settings, config]
        if src.relative_to(ROOT).as_posix() in NATIVE_I18N_SOURCES:
            implicit.append(Path("out/i18n/catalog.h"))
        n.build(obj, rule, src, implicit=implicit, variables=auth_flags)
        objs.append(obj)
    return objs


def auth_crypto_objects(n: Ninja) -> list[Path]:
    # Each selected Mbed TLS source is Apache-2.0 OR GPL-2.0-or-later;
    # this integration selects Apache-2.0. No vendored source is modified.
    n.rule("auth_cc", "mkdir -p $$(dirname $out) && $cc -fno-pic -fno-pie -mcmodel=large $c_flags -I./OpenXJ380/include/auth_compat -I./third_party/mbedtls-src/include -DMBEDTLS_CONFIG_FILE='\"user/auth_mbedtls_config.h\"' -MF $out.d -c $in -o $out", log_desc("CC", "$in"), depfile="$out.d")
    objects = []
    for name in ("asn1parse", "asn1write", "bignum", "bignum_core", "bignum_mod", "bignum_mod_raw", "constant_time",
                 "hmac_drbg", "md", "oid", "pkcs5", "platform", "platform_util", "rsa", "rsa_alt_helpers", "sha256"):
        obj = Path("out/auth") / (name + ".o")
        n.build(obj, "auth_cc", Path("third_party/mbedtls-src/library") / (name + ".c"),
                implicit=[Path("OpenXJ380/include/user/auth_mbedtls_config.h")])
        objects.append(obj)
    return objects


def xapi(n: Ninja) -> tuple[list[Path], Path, Path, Path]:
    """Emit user runtime objects shared by every ELF app."""
    # XAPI is split into common runtime objects plus two mutually exclusive
    # entry shims: start.cpp for GUI apps and constart.cpp for console apps.
    n.comment("XAPI RUNTIME - common runtime objects and GUI/console startup shims")
    i18n_catalog = Path("out/i18n/catalog.h")
    i18n_sources = translation_files(ROOT / "translations")
    n.rule("i18n_catalog", "python3 tools/gen_i18n.py --out $out", log_desc("GEN", "language catalogs"), restat=True)
    n.build(i18n_catalog, "i18n_catalog", "tools/gen_i18n.py", implicit=i18n_sources)
    n.build("i18n", "phony", i18n_catalog)
    xapi_headers = headers("user/xapi/include")
    impl_includes = find_files("user/xapi", (".inc",))
    srcs = sorted(
        p
        for p in find_files("user/xapi", (".cpp", ".S"))
        if p.name not in ("start.cpp", "constart.cpp")
        and "network" not in p.relative_to(ROOT / "user/xapi").parts
    )
    core_objs: list[Path] = []
    media_objs: list[Path] = []
    for src in srcs:
        rel_src = src.relative_to(ROOT / "user/xapi")
        obj = Path("out/xapi") / Path(str(rel_src) + ".o")
        rule = "xapi_as" if src.suffix == ".S" else "xapi_cxx"
        media = src.name in ("xmp3.cpp", "xaudio_player.cpp", "audio_worker.S")
        extra = [Path("third_party/dr_mp3/dr_mp3.h")] if src.name == "xmp3.cpp" else []
        if src.name == "xi18n.cpp":
            extra.append(i18n_catalog)
        n.build(obj, rule, src, implicit=xapi_headers + impl_includes + extra)
        (media_objs if media else core_objs).append(obj)
    media_archive = Path("out/xapi/libxmedia.a")
    n.rule("xapi_media_ar", "rm -f $out && ar rcs $out $in", log_desc("LD", "$out"))
    n.build(media_archive, "xapi_media_ar", media_objs)
    core_objs.append(media_archive)
    core_objs.append(Path("out/xapi/libxnet.a"))
    start_obj = Path("out/xapi/start.cpp.o")
    constart_obj = Path("out/xapi/constart.cpp.o")
    n.build(start_obj, "xapi_head", "user/xapi/start.cpp", implicit=xapi_headers)
    n.build(constart_obj, "xapi_headcon", "user/xapi/constart.cpp", implicit=xapi_headers)
    liballoc = Path("out/xapi/liballoc-x86_64.a")
    n.build(liballoc, "copy", "liballoc-x86_64.a")
    return core_objs, start_obj, constart_obj, liballoc


def user_compile(n: Ninja, out: Path, src: str, flags: str, implicit: list[Path]) -> Path:
    # Most user apps compile one or more C++ objects and then link manually
    # against XAPI objects; using a custom cflags variable keeps rules reusable.
    n.build(out, "user_cxx_custom", src, implicit=implicit, variables={"cflags": flags})
    return out


def user_compile_c(n: Ninja, out: Path, src: str, flags: str, implicit: list[Path]) -> Path:
    n.build(out, "user_cc_custom", src, implicit=implicit, variables={"cflags": flags})
    return out


def user_simple_app(
    n: Ninja,
    name: str,
    src: str,
    core_objs: list[Path],
    liballoc: Path,
    implicit: list[Path],
    *,
    console: bool = False,
    c_source: bool = False,
    extra_flags: str = "",
) -> Path:
    """Emit the common one-source userland app compile/link pattern."""
    target = Path(f"out/{name}")
    obj = Path(f"out/{name}.o")
    extra = " " + extra_flags if extra_flags else ""
    # C-only compatibility targets need a C11 compile line; C++ apps use the
    # shared USER_CFLAGS emitted in the generated FLAGS section.
    if c_source:
        cflags = f"$diagnostic_color {opt_flag()} $DEBUG_FLAG -Wall -ffreestanding -fno-builtin -m64 -mstackrealign -std=c11 -fno-stack-protector -fno-strict-aliasing -fshort-wchar -nostdinc -I ./user/xapi/include -MMD -MP"
        user_compile_c(n, obj, src, cflags + extra, implicit)
    else:
        user_compile(n, obj, src, "$user_cflags" + extra, implicit)
    # GUI apps get start.cpp through core selection; console-style apps keep
    # constart.cpp and intentionally avoid the GUI process startup path.
    if c_source:
        xobjs = core_objs
    elif console:
        xobjs = core_objs
    else:
        xobjs = core_objs + [Path("out/xapi/start.cpp.o")]
    n.build(target, "user_ld", xobjs + [liballoc, obj], variables={"message": log_desc("LD", target.as_posix())})
    return target


def grouped_cpp_app(
    n: Ninja,
    name: str,
    sources: list[str],
    obj_prefix: str,
    core_objs: list[Path],
    liballoc: Path,
    implicit: list[Path],
    *,
    extra_implicit: list[Path] | None = None,
    extra_flags: str = "",
) -> Path:
    """Emit a multi-source C++ GUI app and keep its objects grouped."""
    # Multi-file GUI apps keep object files under out/<obj_prefix>/ so files
    # with common names can coexist and the generated graph stays easy to scan.
    objs: list[Path] = []
    for src in sources:
        src_path = Path(src)
        obj = Path("out") / obj_prefix / src_path.name.replace(".cpp", ".o")
        user_compile(n, obj, f"user/{src}", "$user_cflags" + (" " + extra_flags if extra_flags else ""),
                     implicit + (extra_implicit or []))
        objs.append(obj)
    target = Path(f"out/{name}.elf")
    n.build(target, "user_ld", core_objs + [Path("out/xapi/start.cpp.o"), liballoc] + objs, variables={"message": log_desc("LD", target.as_posix())})
    return target


def rust_gui_app(
    n: Ninja,
    name: str,
    source: str,
    object_path: Path,
    core_objs: list[Path],
    start_obj: Path,
    liballoc: Path,
    rust_libs: list[Path],
    *,
    extra_inputs: list[Path] | None = None,
    link_inputs: list[Path] | None = None,
) -> Path:
    """Emit a no_std Rust GUI app and link it through the userland ELF path."""
    # extra_inputs are rebuild dependencies for rustc; link_inputs are native
    # objects that must be passed to ld.  Keeping them separate prevents header
    # style Rust files from being linked as if they were object files.
    n.build(object_path, "rust_user", source, implicit=extra_inputs)
    target = Path(f"out/{name}.elf")
    n.build(
        target,
        "user_ld",
        core_objs + [start_obj, liballoc, object_path] + (link_inputs or []) + rust_libs,
        variables={"message": log_desc("LD", target.as_posix())},
    )
    return target


def user_apps(n: Ninja, core_objs: list[Path], start_obj: Path, constart_obj: Path, liballoc: Path, rust_libs: list[Path]) -> list[Path]:
    """Emit first-party user ELF targets grouped by startup/link style."""
    # Userland is built directly here so Ninja is the only first-party build
    # entrypoint.
    n.comment("USER APPS - first-party ELF outputs grouped by startup/link style")
    xapi_headers = headers("user/xapi/include")
    user_headers = headers("user/include")
    browser_headers = headers("user/browser")
    common_implicit = xapi_headers + user_headers

    targets: list[Path] = []
    # These three object groups make startup selection explicit.  GUI apps enter
    # through start.cpp, console apps enter through constart.cpp, and browser-ish
    # targets choose their startup object manually because they have custom link
    # requirements.
    gui_core = core_objs + [start_obj]
    console_core = core_objs + [constart_obj]
    browser_core = core_objs

    # Reuse the provider's direct ISO-file mount command with the product's
    # ordinary startup, so it also runs from an existing terminal session.
    targets.append(user_simple_app(n, "mountiso.elf", "OpenXJ380/user/mountiso.cpp", core_objs, liballoc, common_implicit))

    # Original protocol core stays in OpenXJ380; this product adapter alone
    # links native window APIs. No third-party compositor implementation.
    wayland_header = Path("OpenXJ380/user/wayland/server.h")
    display_headers = [wayland_header, Path("user/wayland/transport.h"), Path("user/wayland/software_pixels.h"),
                       Path("user/wayland/dispatch_budget.h"), Path("user/wayland/dmabuf.h"),
                       Path("user/xapi/include/ime_utf8.h")]
    wayland_objects = [Path("out/wayland/server.o"), Path("out/wayland/main.o")]
    user_compile(n, wayland_objects[0], "OpenXJ380/user/wayland/server.cpp", "$user_cflags",
                 common_implicit + [wayland_header, Path("OpenXJ380/include/ime_utf8.h")])
    user_compile(n, wayland_objects[1], "user/wayland/main.cpp", "$user_cflags",
                 common_implicit + display_headers)
    wayland_target = Path("out/wayland.elf")
    n.build(wayland_target, "user_ld", gui_core + [liballoc] + wayland_objects,
            variables={"message": log_desc("LD", wayland_target.as_posix())})
    targets.append(wayland_target)
    x11_header = Path("OpenXJ380/user/x11/xwm.h")
    x11_objects = [Path("out/x11/xwm.o"), Path("out/x11/main.o")]
    user_compile(n, x11_objects[0], "OpenXJ380/user/x11/xwm.cpp", "$user_cflags",
                 common_implicit + [x11_header, Path("OpenXJ380/include/ime_utf8.h")])
    user_compile(n, x11_objects[1], "user/x11/main.cpp", "$user_cflags",
                 common_implicit + display_headers + [x11_header, Path("user/wayland/main.cpp"),
                                                      Path("user/x11/render_mode.h"), Path("user/linux_gui/x11.h"),
                                                      Path("user/linux_gui/runtime.h")])
    x11_target = Path("out/x11.elf")
    n.build(x11_target, "user_ld", gui_core + [liballoc, wayland_objects[0]] + x11_objects,
            variables={"message": log_desc("LD", x11_target.as_posix())})
    targets.append(x11_target)

    targets.append(user_simple_app(n, "linux-gui.elf", "user/linux_gui/main.cpp", core_objs, liballoc,
                                   common_implicit + [Path("user/linux_gui/runtime.h"),
                                                      Path("user/linux_gui/x11.h"),
                                                      Path("user/linux_gui/desktop_entry.h"),
                                                      Path("user/shell/command_parse.h"),
                                                      Path("user/linux_gui/output.h"),
                                                      Path("user/linux_gui/error.h")]))

    # Single-source GUI utilities share the same compile/link path.  Keeping
    # this table compact makes newly added applets easy to compare.
    n.comment("USER APPS: single-source GUI utilities")
    for name, src in (
        ("init.elf", "user/init.cpp"),
        ("sigtest.elf", "user/sigtest.cpp"),
        ("posixdemo.elf", "user/posixdemo.cpp"),
        ("libctest.elf", "user/libctest.cpp"),
        ("fbtest.elf", "user/fbtest.cpp"),
        ("gfxperf.elf", "user/gfxperf.cpp"),
        ("netperf.elf", "user/netperf.cpp"),
        ("msgtest.elf", "user/msgtest.cpp"),
        ("animation-demo.elf", "user/animation_demo.cpp"),
        ("audio-demo.elf", "user/audio_demo.cpp"),
        ("audio-player.elf", "user/audio_player.cpp"),
        ("mp3-decode.elf", "user/mp3_decode.cpp"),
        ("highlight-demo.elf", "user/highlight_demo.cpp"),
        ("cp537.elf", "user/cp537.cpp"),
        ("picturer.elf", "user/picturer/picturer.cpp"),
        ("permission-demo.elf", "user/permission-demo/permission-demo.cpp"),
        ("chat.elf", "user/chat.cpp"),
        ("netcfg.elf", "user/netcfg.cpp"),
        ("shortcutprops.elf", "user/shortcutprops.cpp"),
        ("xmlviewer.elf", "user/xmlviewer.cpp"),
    ):
        app_implicit = common_implicit + ([Path("include/graphics/perf_abi.h")] if name == "gfxperf.elf" else [])
        targets.append(user_simple_app(n, name, src, core_objs, liballoc, app_implicit))

    # ccompat-demo exercises the C-facing XAPI headers, while dyn-hello is a
    # host-built dynamic-linker sample and intentionally does not use user_ld.
    n.comment("USER APPS: C compatibility and host dynamic-linker samples")
    targets.append(user_simple_app(n, "ccompat-demo.elf", "user/ccompat_demo.c", core_objs + [constart_obj], liballoc, xapi_headers, console=True, c_source=True))
    # super_pi runs in the caller's terminal through the direct XAPI startup.
    targets.append(user_simple_app(n, "super_pi.elf", "user/super_pi/super_pi.c", gui_core, liballoc,
                                   xapi_headers, c_source=True, extra_flags="-DXJ380"))
    n.build("out/dyn-hello", "host_cc", "user/dyn_hello.c")
    targets.append(Path("out/dyn-hello"))

    # Larger first-party GUI components are listed explicitly instead of being
    # globbed, so adding/removing a translation unit is a visible build decision.
    shell_sources = [
        "shell/shell_main.cpp",
        "shell/shell_ui.cpp",
        "shell/shell_cmd.cpp",
        "shell/shell_fs.cpp",
        "shell/shell_editor.cpp",
        "shell/shell_tam.cpp",
        "shell/sxah.cpp",
    ]
    fmanager_sources = [
        "fmanager/fmanager.cpp",
        "fmanager/fm_paint.cpp",
        "fmanager/fm_pathp.cpp",
        "fmanager/fm_processp.cpp",
    ]
    login_sources = ["login/login.cpp"]
    dock_sources = ["dock/dock.cpp"]
    desktop_sources = ["desktop/desktop.cpp"]
    ctrlmenu_sources = [
        "ctrlmenu/ctrlmenu.cpp",
        "ctrlmenu/cm_graph.cpp",
        "ctrlmenu/cm_processp.cpp",
        "ctrlmenu/cm_settings.cpp",
        "ctrlmenu/cm_account.cpp",
        "ctrlmenu/cm_wifi.cpp",
    ]
    pinyin_index = Path("out/inmeth_pinyin/lexicon.generated.h")
    n.rule("pinyin_lexicon", "python3 user/inmeth_pinyin/generate_lexicon.py --out $out",
           log_desc("GEN", "offline pinyin lexicon"))
    pinyin_data = [Path("user/inmeth_pinyin/data") / name for name in
                   ("pinyin.txt", "phrases.txt", "frequency.txt", "platform_words.tsv", "SOURCES.json")]
    n.build(pinyin_index, "pinyin_lexicon", Path("user/inmeth_pinyin/generate_lexicon.py"), implicit=pinyin_data)
    targets.append(grouped_cpp_app(n, "inmeth_pinyin",
                                   ["inmeth_pinyin/main.cpp", "inmeth_pinyin/engine.cpp",
                                    "inmeth_pinyin/lexicon.cpp", "inmeth_pinyin/user_model.cpp"],
                                   "inmeth_pinyin", core_objs, liballoc, common_implicit + [pinyin_index],
                                   extra_flags="-I./out/inmeth_pinyin"))
    targets.append(grouped_cpp_app(n, "pinyin_settings", ["inmeth_pinyin/settings.cpp"],
                                   "pinyin_settings", core_objs, liballoc, common_implicit))
    installer_sources = ["installer/installer.cpp", "installer/installer_hidden.cpp"]

    n.comment("USER APPS: desktop shell, login, dock, desktop, file manager, control menu")
    targets.append(grouped_cpp_app(n, "shell", shell_sources, "shell", core_objs, liballoc, common_implicit))
    targets.append(grouped_cpp_app(n, "login", login_sources, "login", core_objs, liballoc, common_implicit))
    targets.append(grouped_cpp_app(n, "dock", dock_sources, "dock", core_objs, liballoc, common_implicit))
    targets.append(grouped_cpp_app(n, "snippingtool", ["snippingtool/snippingtool.cpp"], "snippingtool", core_objs, liballoc,
                                   common_implicit))
    targets.append(grouped_cpp_app(n, "desktop", desktop_sources, "desktop", core_objs, liballoc, common_implicit))
    targets.append(grouped_cpp_app(n, "fmanager", fmanager_sources, "fmanager", core_objs, liballoc, common_implicit))
    targets.append(grouped_cpp_app(n, "ctrlmenu", ctrlmenu_sources, "ctrlmenu", core_objs, liballoc, common_implicit))
    # The codec is integer-only. Keep its state out of SIMD registers and the
    # red zone across native syscall/interrupt entry.
    targets.append(grouped_cpp_app(n, "xarchive",
                                   ["xarchive/archive.cpp", "xarchive/deflate.cpp", "xarchive/cli.cpp",
                                    "xarchive/xarchive.cpp"],
                                   "xarchive", core_objs, liballoc, common_implicit,
                                   extra_flags="-mgeneral-regs-only -mno-red-zone"))
    n.comment("USER APPS: Rust GUI tools and small C++ tools")
    rust_i18n = ROOT / "user/rust_i18n.rs"
    rust_text = ROOT / "user/rust_text.rs"
    targets.append(
        rust_gui_app(
            n,
            "xjver",
            "user/xjver/xjver.rs",
            Path("out/xjver/xjver.rs.o"),
            core_objs,
            start_obj,
            liballoc,
            rust_libs,
            extra_inputs=[rust_i18n, rust_text],
        )
    )
    targets.append(grouped_cpp_app(n, "elfrun", ["elfrun/elfrun.cpp"], "elfrun", core_objs, liballoc,
                                   common_implicit + [Path("user/shell/command_parse.h")]))
    # launcher.rs imports its input queue and key constants. Rustc discovers them at
    # compile time, but Ninja still needs it as an implicit input so key/window
    # constant edits rebuild out/launcher.elf.
    targets.append(
        rust_gui_app(
            n,
            "launcher",
            "user/launcher/launcher.rs",
            Path("out/launcher/launcher.rs.o"),
            core_objs,
            start_obj,
            liballoc,
            rust_libs,
            extra_inputs=[ROOT / "user/launcher/xapi_keys.rs", ROOT / "user/launcher/input.rs", rust_i18n, rust_text],
        )
    )
    targets.append(
        rust_gui_app(
            n,
            "calc",
            "user/calc/calc.rs",
            Path("out/calc/calc.rs.o"),
            core_objs,
            start_obj,
            liballoc,
            rust_libs,
            extra_inputs=[rust_i18n, rust_text],
        )
    )
    targets.append(grouped_cpp_app(n, "texter", ["texter/texter.cpp"], "texter", core_objs, liballoc, common_implicit))
    targets.append(grouped_cpp_app(n, "alarmclock", ["alarmclock/alarmclock.cpp"], "alarmclock", core_objs, liballoc, common_implicit))
    targets.append(grouped_cpp_app(n, "calendar", ["calendar/calendar.cpp"], "calendar", core_objs, liballoc, common_implicit))
    xphoton_sources = [
        "xphoton/main.cpp", "xphoton/app.cpp", "xphoton/ui.cpp",
        "xphoton/canvas.cpp", "xphoton/tools.cpp", "xphoton/history.cpp",
        "xphoton/image_io.cpp", "xphoton/png_codec.cpp",
    ]
    targets.append(grouped_cpp_app(
        n, "xphoton", xphoton_sources, "xphoton", core_objs, liballoc, common_implicit,
        extra_implicit=headers("user/xphoton") + [
            ROOT / "third_party/litehtml/containers/test/lodepng.cpp",
            ROOT / "third_party/litehtml/containers/test/lodepng.h",
        ],
    ))
    gallery_sources = [
        "gallery/main.cpp", "gallery/app.cpp", "gallery/ui.cpp", "gallery/library.cpp",
        "xphoton/canvas.cpp", "xphoton/tools.cpp", "xphoton/history.cpp",
        "xphoton/image_io.cpp", "xphoton/png_codec.cpp",
    ]
    targets.append(grouped_cpp_app(
        n, "gallery", gallery_sources, "gallery", core_objs, liballoc, common_implicit,
        extra_implicit=headers("user/gallery", "user/xphoton", "user/picturer") + [
            ROOT / "third_party/litehtml/containers/test/lodepng.cpp",
            ROOT / "third_party/litehtml/containers/test/lodepng.h",
        ],
    ))
    targets.append(grouped_cpp_app(n, "taskmgr", ["taskmgr/taskmgr.cpp"], "taskmgr", core_objs, liballoc, common_implicit))
    targets.append(grouped_cpp_app(n, "filedlg", ["filedlg/filedlg.cpp"], "filedlg", core_objs, liballoc, common_implicit))
    targets.append(
        grouped_cpp_app(
            n,
            "installer",
            installer_sources,
            "installer",
            core_objs,
            liballoc,
            common_implicit,
            extra_implicit=[ROOT / "include/installer_protocol.h", ROOT / "user/installer/installer_hidden.h"],
        )
    )

    # bcms-sp is a console/browser support program.  It uses constart.cpp but
    # otherwise follows the userland ELF link shape.
    n.comment("USER APPS: browser support console program")
    bcms_obj = user_compile(n, Path("out/bcms-sp.elf.o"), "user/bcms-sp.cpp", "$user_cflags", common_implicit)
    n.build("out/bcms-sp.elf", "user_ld", browser_core + [constart_obj, liballoc, bcms_obj], variables={"message": log_desc("LD", "out/bcms-sp.elf")})
    targets.append(Path("out/bcms-sp.elf"))

    # busyterm is Rust userland code, but the terminal engine is C libvterm.
    # Compile libvterm objects separately and link them as native inputs.
    n.comment("USER APPS: busyterm Rust app plus C libvterm objects")
    libvterm_sources = find_files("third_party/libvterm/src", (".c",), max_depth=1)
    libvterm_objs: list[Path] = []
    for src in libvterm_sources:
        obj = Path("out/libvterm") / src.name.replace(".c", ".o")
        n.build(obj, "libvterm_cc", src)
        libvterm_objs.append(obj)
    targets.append(
        rust_gui_app(
            n,
            "busyterm",
            "user/busyterm.rs",
            Path("out/busyterm.rs.o"),
            core_objs,
            start_obj,
            liballoc,
            rust_libs,
            extra_inputs=[rust_i18n, rust_text, Path("user/busyterm_shell.rs")],
            link_inputs=libvterm_objs,
        )
    )

    # Mbed TLS keeps an explicit allow-list; do not glob the whole vendored tree
    # because unused files may need unsupported libc pieces.
    n.comment("USER APPS: Mbed TLS allow-list shared by httpget, nut, browser")
    mbedtls_sources = [
        "aes.c",
        "aria.c",
        "asn1parse.c",
        "asn1write.c",
        "base64.c",
        "bignum.c",
        "bignum_core.c",
        "bignum_mod.c",
        "bignum_mod_raw.c",
        "block_cipher.c",
        "camellia.c",
        "ccm.c",
        "chacha20.c",
        "chachapoly.c",
        "cipher.c",
        "cipher_wrap.c",
        "cmac.c",
        "constant_time.c",
        "ctr_drbg.c",
        "debug.c",
        "des.c",
        "dhm.c",
        "ecdh.c",
        "ecdsa.c",
        "ecjpake.c",
        "ecp.c",
        "ecp_curves.c",
        "ecp_curves_new.c",
        "error.c",
        "gcm.c",
        "hkdf.c",
        "hmac_drbg.c",
        "md.c",
        "md5.c",
        "mps_reader.c",
        "mps_trace.c",
        "nist_kw.c",
        "oid.c",
        "pem.c",
        "pk.c",
        "pk_ecc.c",
        "pk_wrap.c",
        "pkcs12.c",
        "pkcs5.c",
        "pkparse.c",
        "pkwrite.c",
        "platform.c",
        "platform_util.c",
        "poly1305.c",
        "psa_crypto.c",
        "psa_crypto_aead.c",
        "psa_crypto_cipher.c",
        "psa_crypto_driver_wrappers_no_static.c",
        "psa_crypto_ecp.c",
        "psa_crypto_ffdh.c",
        "psa_crypto_hash.c",
        "psa_crypto_mac.c",
        "psa_crypto_pake.c",
        "psa_crypto_rsa.c",
        "psa_crypto_slot_management.c",
        "psa_util.c",
        "ripemd160.c",
        "rsa.c",
        "rsa_alt_helpers.c",
        "sha1.c",
        "sha256.c",
        "sha3.c",
        "sha512.c",
        "ssl_ciphersuites.c",
        "ssl_client.c",
        "ssl_debug_helpers_generated.c",
        "ssl_msg.c",
        "ssl_tls.c",
        "ssl_tls12_client.c",
        "ssl_tls13_client.c",
        "ssl_tls13_generic.c",
        "ssl_tls13_keys.c",
        "threading.c",
        "version.c",
        "version_features.c",
        "x509.c",
        "x509_create.c",
        "x509_crl.c",
        "x509_crt.c",
        "x509_csr.c",
        "x509write.c",
        "x509write_crt.c",
        "x509write_csr.c",
    ]
    mbedtls_objs: list[Path] = []
    for name in mbedtls_sources:
        src = Path("third_party/mbedtls-src/library") / name
        obj = Path("out/httpget/mbedtls") / name.replace(".c", ".o")
        n.build(obj, "mbedtls_cc", src)
        mbedtls_objs.append(obj)

    # httpget and nut both reuse the same Mbed TLS object set.  The separate
    # app object lists below keep their public entrypoints independent while
    # avoiding duplicate TLS source declarations.
    httpget_objs: list[Path] = []
    for name in ("httpget.cpp", "https_client.cpp", "http_tls_compat.cpp"):
        obj = Path("out/httpget") / name.replace(".cpp", ".o")
        user_compile(n, obj, f"user/{name}", "$mbedtls_cflags $user_cflags", common_implicit)
        httpget_objs.append(obj)
    network_objs: list[Path] = []
    for source in find_files("user/xapi/network", (".cpp",)):
        obj = Path("out/xapi/network") / (source.name + ".o")
        user_compile(n, obj, source, "$mbedtls_cflags $user_cflags", common_implicit)
        network_objs.append(obj)
    n.rule("xapi_net_ar", "python3 tools/build_xnet_library.py --output $out --builtins-file out/browser-builtins.path $in",
           log_desc("LD", "$out"))
    n.build("out/xapi/libxnet.a", "xapi_net_ar",
            network_objs + mbedtls_objs,
            implicit=[Path("out/browser-builtins.path"), Path("tools/build_xnet_library.py")])
    browser_builtins = Path("out/browser-builtins.path")
    n.build(browser_builtins, "browser_builtins")
    n.build(
        "out/httpget.elf",
        "link_with_builtins",
        gui_core + [liballoc] + httpget_objs + mbedtls_objs,
        implicit=[browser_builtins],
        variables={"ldflags": "-Ttext=0x200000", "message": log_desc("LD", "out/httpget.elf")},
    )
    targets.append(Path("out/httpget.elf"))

    nut_specs = [
        ("out/nut/main.o", "user/nut/main.cpp"),
        ("out/nut/https_client.o", "user/https_client.cpp"),
        ("out/nut/http_tls_compat.o", "user/http_tls_compat.cpp"),
    ]
    nut_objs: list[Path] = []
    for obj, src in nut_specs:
        user_compile(n, Path(obj), src, "$mbedtls_cflags $user_cflags", common_implicit)
        nut_objs.append(Path(obj))
    n.build(
        "out/nut.elf",
        "link_with_builtins",
        gui_core + [liballoc] + nut_objs + mbedtls_objs,
        implicit=[browser_builtins],
        variables={"ldflags": "-Ttext=0x200000", "message": log_desc("LD", "out/nut.elf")},
    )
    targets.append(Path("out/nut.elf"))

    # Browser hosted objects are built with a less freestanding C++ profile and
    # then linked into the user ELF with explicit libstdc++ support libraries.
    n.comment("USER APPS: browser hosted-parser and image-decoder dependencies")
    litehtml_sources = find_files("third_party/litehtml/src", (".cpp",), max_depth=1)
    litehtml_objs: list[Path] = []
    for src in litehtml_sources:
        obj = Path("out/browser/litehtml") / src.name.replace(".cpp", ".o")
        rule = "litehtml_encodings_cxx" if src.name == "encodings.cpp" else "litehtml_cxx"
        if src.name == "background.cpp":
            n.build(obj, rule, src, variables={"browser_hosted_cxxflags":
                "$BROWSER_HOSTED_CXXFLAGS -include user/browser/browser_layout_math.h"},
                implicit=[Path("user/browser/browser_layout_math.h"), Path("user/browser/browser_js_math.h")])
        else:
            n.build(obj, rule, src)
        litehtml_objs.append(obj)

    # Gumbo is vendored through litehtml and follows the same hosted-browser
    # profile as litehtml's C++ objects.
    gumbo_objs: list[Path] = []
    for src in find_files("third_party/litehtml/src/gumbo", (".c",), max_depth=1):
        obj = Path("out/browser/gumbo") / src.name.replace(".c", ".o")
        n.build(obj, "browser_hosted_cc", src)
        gumbo_objs.append(obj)

    # Browser only needs WebP decode support.  Keep this as a decoder allow-list
    # instead of building every vendored libwebp component, which would pull in
    # encoder/mux code and additional hosted-library assumptions.
    webp_sources = [
        "dec/alpha_dec.c",
        "dec/buffer_dec.c",
        "dec/frame_dec.c",
        "dec/idec_dec.c",
        "dec/io_dec.c",
        "dec/quant_dec.c",
        "dec/tree_dec.c",
        "dec/vp8_dec.c",
        "dec/vp8l_dec.c",
        "dec/webp_dec.c",
        "dsp/alpha_processing.c",
        "dsp/cpu.c",
        "dsp/dec.c",
        "dsp/dec_clip_tables.c",
        "dsp/filters.c",
        "dsp/lossless.c",
        "dsp/rescaler.c",
        "dsp/upsampling.c",
        "dsp/yuv.c",
        "utils/bit_reader_utils.c",
        "utils/color_cache_utils.c",
        "utils/filters_utils.c",
        "utils/huffman_utils.c",
        "utils/palette.c",
        "utils/quant_levels_dec_utils.c",
        "utils/random_utils.c",
        "utils/rescaler_utils.c",
        "utils/thread_utils.c",
        "utils/utils.c",
    ]
    webp_objs: list[Path] = []
    for item in webp_sources:
        src = Path("user/browser/third_party/libwebp/src") / item
        obj = Path("out/browser/libwebp") / item.replace(".c", ".o")
        n.build(obj, "browser_hosted_cc", src)
        webp_objs.append(obj)

    # QuickJS core is MIT licensed. Do not link its OS/libc or module-loader bindings.
    quickjs_objs: list[Path] = []
    for name in ("quickjs.c", "libregexp.c", "libunicode.c", "cutils.c", "dtoa.c"):
        src = Path("third_party/quickjs") / name
        obj = Path("out/browser/quickjs") / name.replace(".c", ".o")
        n.build(obj, "browser_hosted_cc", src, variables={"browser_hosted_cflags":
            '$BROWSER_HOSTED_CFLAGS -fwrapv -D_GNU_SOURCE -DCONFIG_XJ380_SINGLE_THREAD '
            '-include user/browser/browser_js_math_redirect.h -DCONFIG_VERSION=\\\"2026-06-04\\\"'},
            implicit=[Path("user/browser/browser_js_math_redirect.h"), Path("user/browser/browser_js_math.h")])
        quickjs_objs.append(obj)
    browser_math = Path("out/browser/browser_js_math.o")
    n.build(browser_math, "browser_hosted_cc", "user/browser/browser_js_math.c",
            variables={"browser_hosted_cflags": "$BROWSER_HOSTED_CFLAGS -fno-builtin -ffp-contract=off"},
            implicit=find_files("third_party/musl_math", (".c", ".h")))
    quickjs_objs.append(browser_math)

    # First-party browser glue is compiled after the vendored parsers/decoders
    # so the final link line reads from platform code toward dependencies.
    browser_objs: list[Path] = []
    for name in ("browser_app.cpp", "browser_js.cpp", "browser_js_native.cpp", "browser_fetch.cpp",
                 "browser_content_encoding.cpp", "browser_alloc_guard.cpp", "browser_image_decode.cpp",
                 "browser_inline_svg.cpp", "browser_gradients.cpp",
                 "browser_parser_memory.cpp"):
        src = Path("user/browser") / name
        obj = Path("out/browser") / name.replace(".cpp", ".o")
        n.build(obj, "browser_hosted_cxx", src, implicit=xapi_headers + user_headers + browser_headers)
        browser_objs.append(obj)
    browser_deflate = Path("out/browser/archive_deflate.o")
    n.build(browser_deflate, "browser_hosted_cxx", "user/xarchive/deflate.cpp",
            implicit=[Path("user/xarchive/deflate.h")])
    browser_objs.append(browser_deflate)
    browser_start = Path("out/browser/browser_start.o")
    browser_bridge = Path("out/browser/browser_http_bridge.o")
    user_compile(n, browser_bridge, "user/browser/browser_http_bridge.cpp", "$user_cflags", common_implicit + browser_headers)
    browser_objs.append(browser_bridge)
    user_compile(n, browser_start, "user/browser/browser_start.cpp", "$user_cflags", common_implicit + browser_headers)
    # Keep the optimized heap local to the browser process. Its TLS startup,
    # hosted libraries and XAPI callbacks must all use the same malloc family.
    # BROWSER_HEAP_BINS=0 restores the ordinary runtime for comparison/rollback.
    browser_runtime = browser_core
    browser_stdlib = Path("out/browser/stdlib_bins.o")
    user_compile(n, browser_stdlib, "user/xapi/stdlib.cpp", "$user_cflags -DXAPI_HEAP_BINS=1",
                 common_implicit + [Path("user/xapi/heap_bins.h")])
    if os.environ.get("BROWSER_HEAP_BINS", "1") != "0":
        browser_runtime = [browser_stdlib if obj == Path("out/xapi/stdlib.cpp.o") else obj for obj in browser_core]
    n.build(
        "out/browser.elf",
        "link_browser",
        browser_runtime + [liballoc, browser_start] + browser_objs + litehtml_objs + gumbo_objs + webp_objs + quickjs_objs + [Path("out/httpget/https_client.o"), Path("out/httpget/http_tls_compat.o")] + mbedtls_objs,
        implicit=[browser_builtins, Path("user/browser/browser_eh_frame.ld")],
    )
    targets.append(Path("out/browser.elf"))

    return targets


def kmods(n: Ninja, modules, provider_base: str) -> list[Path]:
    """Build common modules and select the GPU checkout owned by XJ380."""
    targets = modules.emit(n, provider_base, enable_gpu=False)
    gpu_module = modules.emit_gpu(n, ROOT, modules.GPU_SOURCE_ROOT, provider_base)
    targets.append(gpu_module)

    n.comment("KMOD: XJ380 graphics and windowing product layer")
    graphics_sources = collect_graphics_module_sources()
    graphics_objs: list[Path] = []
    for source in sorted(graphics_sources):
        obj = Path("out/kmod/graphics") / source.relative_to(ROOT).with_suffix(".o")
        implicit = [Path("out/i18n/catalog.h")] if source.relative_to(ROOT).as_posix() in NATIVE_I18N_SOURCES else []
        n.build(obj, "graphics_kmod_cxx", source, implicit=implicit)
        graphics_objs.append(obj)
    graphics_font = Path("out/kmod/graphics/hankaku.o")
    n.build(graphics_font, "objcopy_bin", "font/hankaku.bin", variables={"bin_input": "./font/hankaku.bin"})
    graphics_objs.append(graphics_font)
    graphics_build_id = "kmod/graphics/build_id.ld"
    n.build(
        "out/graphics.sys",
        "kmod_link",
        graphics_objs + [gpu_module],
        implicit=[graphics_build_id],
        variables={"ldflags": "-nostdlib -Wl,-e,dlmain -Wl,-Bsymbolic -Wl,-z,muldefs "
                              f"-Wl,--build-id=sha1,-T,{graphics_build_id}"},
    )
    targets.append(Path("out/graphics.sys"))
    return targets


def stardust_example(
    n: Ninja,
    name: str,
    framework_sources: list[str],
    cxxflags: str,
    core_objs: list[Path],
    start_obj: Path,
    liballoc: Path,
) -> Path:
    # StardustUI is a submodule-style framework: build examples in-place first,
    # then copy the resulting ELFs into out/ for image staging.
    base = Path(f"frameworks/StardustUI/examples/{name}")
    if not (ROOT / base).is_dir():
        return Path()
    obj_dir = Path(f"out/stardustui/{name}/obj")
    objs: list[Path] = []
    app_obj = obj_dir / f"{name}.o"
    n.build(
        app_obj,
        "stardust_cxx",
        base / f"{name}.cpp",
        implicit=headers("user/xapi/include") + [Path("frameworks/StardustUI/examples/i18n.hpp")],
        variables={"cflags": cxxflags + " -DSTARDUSTUI_PRODUCT_I18N -Iuser/xapi/include"},
    )
    objs.append(app_obj)
    for item in framework_sources + ["src/platforms/xj380.cpp"]:
        src = Path("frameworks/StardustUI") / item
        obj = obj_dir / "framework" / item.removeprefix("src/").replace(".cpp", ".o")
        n.build(obj, "stardust_cxx", src, variables={"cflags": cxxflags})
        objs.append(obj)
    target = Path(f"frameworks/StardustUI/examples/{name}/build/xj380/{name}.elf")
    n.build(target, "stardust_ld", core_objs + [start_obj, liballoc] + objs, variables={"message": log_desc("LD", target.as_posix())})
    app_out = Path(f"out/{name}.elf")
    n.build(app_out, "copy", target)
    return app_out


def stardust(n: Ninja, core_objs: list[Path], start_obj: Path, liballoc: Path) -> list[Path]:
    """Emit StardustUI example binaries copied into the image payload."""
    n.comment("STARDUSTUI EXAMPLES - framework examples copied into out/")
    # helloworld intentionally uses the smaller framework slice, while layout
    # and duckchat use the fuller component set.  Keeping the two lists separate
    # makes example size/capability changes obvious in diffs.
    hello_sources = [
        "src/file.cpp",
        "src/sytel.cpp",
        "src/text/font.cpp",
        "src/text/text_renderer.cpp",
        "src/text/rasterizer/rasterizer.cpp",
        "src/text/truetype/face.cpp",
        "src/window.cpp",
        "src/components/base.cpp",
        "src/components/lable.cpp",
        "src/components/button.cpp",
        "src/components/scrollbar.cpp",
        "src/components/textbox.cpp",
    ]
    full_sources = [
        "src/file.cpp",
        "src/network.cpp",
        "src/theme.cpp",
        "src/sytel.cpp",
        "src/text/font.cpp",
        "src/text/text_renderer.cpp",
        "src/text/rasterizer/rasterizer.cpp",
        "src/text/truetype/face.cpp",
        "src/window.cpp",
        "src/components/base.cpp",
        "src/components/lable.cpp",
        "src/components/button.cpp",
        "src/components/canvas.cpp",
        "src/components/scrollbar.cpp",
        "src/components/textbox.cpp",
        "src/components/flex.cpp",
    ]
    hello_flags = f"$diagnostic_color -Iframeworks/StardustUI -Iframeworks/StardustUI/includes -DXJ380 {opt_flag()} $DEBUG_FLAG -Wall -ffreestanding -fno-builtin -m64 -mstackrealign -std=gnu++17 -fno-stack-protector -fno-exceptions -fno-strict-aliasing -fno-rtti -fshort-wchar -nostdinc -Wno-write-strings -MMD -MP"
    opt_flags = f"$diagnostic_color -Iframeworks/StardustUI -Iframeworks/StardustUI/includes -DXJ380 {opt_flag()} $DEBUG_FLAG -Wall -ffreestanding -fno-builtin -m64 -mstackrealign -std=gnu++17 -fno-stack-protector -fno-exceptions -fno-strict-aliasing -fno-rtti -fno-use-cxa-atexit -fshort-wchar -nostdinc -Wno-write-strings -MMD -MP"
    targets = [
        stardust_example(n, "helloworld", hello_sources, hello_flags, core_objs, start_obj, liballoc),
        stardust_example(n, "layout", full_sources, opt_flags, core_objs, start_obj, liballoc),
    ]
    duck = stardust_example(n, "duckchat", full_sources, opt_flags, core_objs, start_obj, liballoc)
    if duck != Path():
        targets.append(duck)
    return [t for t in targets if t != Path()]


def phony(n: Ninja, name: str, deps: list[Path | str]) -> None:
    """Emit compatibility targets such as `all`, `kmods`, and `build_xapi`."""
    n.build(name, "phony", deps)


def write_if_changed(path: Path, content: str) -> bool:
    """Write generated files only when bytes actually change.

    build.ninja is intentionally checked before every normal Ninja run.  If the
    generator rewrote identical content each time, Ninja would treat its own
    manifest as changed and restart repeatedly.
    """
    if path.exists() and path.read_text(encoding="utf-8") == content:
        return False
    path.write_text(content, encoding="utf-8")
    return True


def main() -> None:
    require_unlocked(ROOT)
    # Generation is deterministic for a given checkout/environment.  Toolchain
    # probes happen here so generated flags and Rust library paths are visible
    # at the top of build.ninja.
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", default=str(OUT))
    parser.add_argument(
        "--fail-if-changed",
        action="store_true",
        help="write the manifest, then fail if it changed so Ninja can be rerun with the fresh graph",
    )
    args = parser.parse_args()

    installer_fs = os.environ.get("INSTALLER_FS", "ext4")
    if installer_fs != "ext4":
        parser.error("INSTALLER_FS must be ext4")

    # Environment knobs keep the same defaults as the historical build.
    builtin_xhci = os.environ.get("BUILTIN_XHCI", "1") == "1"
    cpp_extra = " -DXHCI_BUILTIN" if builtin_xhci else ""
    release_edition = (os.environ.get("XJ380_FINAL_RELEASE_MODE") == "1" or
                       os.environ.get("CONFIG_BUILD_EDITION_RELEASE") == "1")
    edition_define = "-DCONFIG_BUILD_EDITION_RELEASE" if release_edition else ""
    host_gcc = os.environ.get("HOST_GCC", "gcc")
    host_gcc_triple = cmd_output([host_gcc, "-dumpmachine"])
    rust_target = os.environ.get("RUST_TARGET", "x86_64-unknown-none")
    rustc = find_rustc()
    rust_libs = rust_target_libs(rustc, rust_target)

    n = Ninja()
    n.comment("Generated by tools/gen_ninja.py. Run `ninja reconfigure` after changing the build graph.")
    n.comment("Edit tools/gen_ninja.py, not this generated build.ninja file.")
    n.var("ninja_required_version", "1.10")
    n.var("installer_fs", installer_fs)
    n.var("cc", os.environ.get("CC", os.environ.get("COMPILER_PREFIX", "") + "clang"))
    n.var("cxx", os.environ.get("CPP", os.environ.get("COMPILER_PREFIX", "") + "clang++"))
    n.var("nasm", os.environ.get("NASM", os.environ.get("COMPILER_PREFIX", "") + "nasm"))
    n.var("ld", os.environ.get("LD", os.environ.get("COMPILER_PREFIX", "") + "ld"))
    n.var("objc", os.environ.get("OBJC", os.environ.get("COMPILER_PREFIX", "") + "objcopy"))
    n.var("host_cc", os.environ.get("HOST_CC", "cc"))
    n.var("user_cc", os.environ.get("CC", os.environ.get("COMPILER_PREFIX", "") + "clang"))
    n.var("user_cxx", os.environ.get("CXX", "g++"))
    n.var("user_ld", os.environ.get("LD", "ld"))
    n.var("rustc", rustc)
    n.var("rust_target", rust_target)
    n.line()
    # The generated FILES section is intentionally verbose: it lets a developer
    # inspect exactly what the generator discovered without reading Python code.
    n.comment("FILES - generated source and header discovery lists")
    # These root lists intentionally feed both the readable FILES section and
    # root_objects(); one scan owns both display and build behavior.
    provider_config = load_kernel_provider_config()
    provider_base = str(provider_config.get("provider_base", "OpenXJ380")).strip("/")
    module_spec = importlib.util.spec_from_file_location("kernel_modules", ROOT / provider_base / "tools/kernel_modules.py")
    kernel_modules = importlib.util.module_from_spec(module_spec)
    module_spec.loader.exec_module(kernel_modules)
    # Check the selected provider's reviewed native driver inputs before
    # emitting compile/link edges. This is a scoped source drift guard.
    ext4_provider = ROOT / provider_base
    if (ext4_provider / "driver/fs/ext4").is_dir():
        subprocess.run([sys.executable, str(ext4_provider / "tools/check_ext4_sources.py"),
                        "--root", str(ext4_provider)], check=True, stdout=subprocess.DEVNULL)
    if (ext4_provider / "driver/fs/ntfs").is_dir():
        subprocess.run([sys.executable, str(ext4_provider / "tools/check_ntfs_sources.py"),
                        "--root", str(ext4_provider)], check=True, stdout=subprocess.DEVNULL)
    if (ext4_provider / "driver/fs/iso9660").is_dir():
        subprocess.run([sys.executable, str(ext4_provider / "tools/check_iso9660_sources.py"),
                        "--root", str(ext4_provider)], check=True, stdout=subprocess.DEVNULL)
    root_source_roots = [f"{provider_base}/{item}" for item in provider_config["provider_roots"]]
    root_source_roots.extend(str(item) for item in provider_config["local_overrides"])
    nasm_files, asm_files, c_files, cpp_files = collect_openxj380_sources()
    uacpi_sources = f"{provider_base}/third_party/uacpi/source"
    c_files.extend(find_files(uacpi_sources, (".c",), max_depth=1))
    root_source_roots.append(uacpi_sources)
    if builtin_xhci:
        provider_xhci = f"{provider_base}/kmod/xhci"
        cpp_files.extend(ROOT / provider_xhci / name for name in kernel_modules.XHCI_SOURCES)
        root_source_roots.append(provider_xhci)
    xapi_sources = sorted(
        p
        for p in find_files("user/xapi", (".cpp", ".S"))
        if p.name not in ("start.cpp", "constart.cpp")
        and "network" not in p.relative_to(ROOT / "user/xapi").parts
    )
    n.var("BUILTIN_XHCI", "1" if builtin_xhci else "0")
    n.var("KERNEL_PROVIDER", "OpenXJ380")
    n.var("OPENXJ380_CLEAR_RUN", os.environ.get("OPENXJ380CONFIG_CLEAR_RUN", "0"))
    n.var("ROOT_SOURCE_DIRS", " ".join(root_source_roots))
    n.var_list("NASM_FILES", nasm_files)
    n.var_list("ASM_FILES", asm_files)
    n.var_list("C_FILES", c_files)
    n.var_list("CPP_FILES", cpp_files)
    n.var_list("HEADER_FILES", headers("OpenXJ380/include", "include"))
    n.var_list("XAPI_SOURCES", xapi_sources)
    n.var_list("XAPI_HEADERS", headers("user/xapi/include"))
    n.var_list("USER_HEADERS", headers("user/include"))
    n.var_list("BROWSER_HEADERS", headers("user/browser"))
    n.var_list("BOOT_HEADERS", find_files("boot/include", (".h", ".hpp")) +
               [Path("include/efi/root_binding.h"), Path("include/installer/payloads.h")])
    n.var_list("LIBVTERM_SOURCES", find_files("third_party/libvterm/src", (".c",), max_depth=1))
    n.var_list("LITEHTML_SOURCES", find_files("third_party/litehtml/src", (".cpp",), max_depth=1))
    n.var_list("GUMBO_SOURCES", find_files("third_party/litehtml/src/gumbo", (".c",), max_depth=1))
    n.var_list("KMOD_E1000_SOURCES", find_files(f"{provider_base}/kmod/e1000", (".cpp",), max_depth=1))
    n.var_list("KMOD_RTL8139_SOURCES", find_files(f"{provider_base}/kmod/rtl8139", (".cpp",), max_depth=1))
    n.var_list("KMOD_VIRTIO_NET_SOURCES", find_files(f"{provider_base}/kmod/virtio-net", (".cpp",), max_depth=1))
    n.line()
    # Emit uppercase canonical flag variables first, then lowercase aliases for
    # older generated rule bodies.  That makes the build options readable while
    # preserving compatibility with existing variable names.
    n.comment("FLAGS - canonical compile and link options")
    n.var("UACPI_FLAGS", f"-I./{provider_base}/third_party/uacpi/include -I./{provider_base}/driver/acpi "
          "-DUACPI_OVERRIDE_TYPES -DUACPI_DEFAULT_LOOP_TIMEOUT_SECONDS=5")
    n.var("OPT_LEVEL", opt_level())
    n.var("OPT_FLAG", "-O$OPT_LEVEL")
    n.var("MODE_OPT_FLAG", mode_opt_flag())
    n.var("HOST_OPT_FLAG", host_opt_flag())
    n.var("DEBUG_FLAG", debug_flag())
    n.var("EDITION_FLAGS", edition_define)
    n.var("RUST_DEBUG_FLAGS", rust_debug_flags())
    n.var("RUST_OPT_FLAG", "-C opt-level=$OPT_LEVEL")
    n.var("DIAGNOSTIC_COLOR", c_diagnostic_color_flag())
    n.var("RUST_DIAGNOSTIC_COLOR", rust_diagnostic_color_flag())
    n.var("NASM_FLAGS", "-f elf64 -DX86_64_TARGET -DUEFI")
    n.var("ASM_FLAGS", "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG -mno-red-zone -mstackrealign -nostdlib -ffreestanding -fno-builtin -m64 -fno-stack-protector -fno-exceptions -fno-strict-aliasing -mno-80387 -MMD -MP")
    # The provider kernel is always compiled with its headless/quiet feature switch.
    kernel_clear_run_define = " -DOPENXJ380CONFIG_CLEAR_RUN"
    n.var("C_FLAGS", "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG -mno-red-zone -mstackrealign -nostdlib -ffreestanding -fno-builtin -m64 -fno-stack-protector -fno-exceptions -fno-strict-aliasing -std=c11 -fshort-wchar -nostdinc -mno-80387 -I./OpenXJ380/include -I./include -MMD -MP" + kernel_clear_run_define + " $EDITION_FLAGS")
    n.var("CPP_FLAGS", "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG -mno-red-zone -mstackrealign -nostdlib -ffreestanding -fno-builtin -m64 -fno-stack-protector -fno-exceptions -fno-strict-aliasing -fno-rtti -std=gnu++17 -fshort-wchar -nostdinc -fno-use-cxa-atexit -fno-threadsafe-statics -mno-80387 -Wno-int-to-pointer-cast -Wno-macro-redefined -Wno-c11-extensions -Wno-c99-extensions -Wno-gnu-statement-expression-from-macro-expansion -I./OpenXJ380/include -I./include -Wno-writable-strings -Wno-c++11-narrowing -MMD -MP -DXJ380" + cpp_extra + kernel_clear_run_define + " $EDITION_FLAGS")
    n.var("SPECIAL_CPP_FLAGS", "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG -mno-red-zone -mstackrealign -nostdlib -ffreestanding -fno-builtin -m64 -fno-stack-protector -fno-exceptions -fno-strict-aliasing -fno-rtti -std=gnu++17 -fshort-wchar -nostdinc -fno-use-cxa-atexit -fno-threadsafe-statics -mno-80387 -Wno-int-to-pointer-cast -Wno-macro-redefined -Wno-c11-extensions -Wno-c99-extensions -Wno-gnu-statement-expression-from-macro-expansion -I./OpenXJ380/include -I./include -Wno-writable-strings -Wno-c++11-narrowing -MMD -MP" + cpp_extra + " $EDITION_FLAGS")
    n.var("BOOT_C_FLAGS", "$DIAGNOSTIC_COLOR $MODE_OPT_FLAG $DEBUG_FLAG -I ./boot/include -Wextra -e efi_main -nostdinc -nostdlib -fno-builtin -Wl,--subsystem,10 -fshort-wchar $EDITION_FLAGS")
    n.var("USER_CFLAGS", "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG -Wall -ffreestanding -fno-builtin -m64 -mstackrealign -std=c++11 -fno-stack-protector -fno-exceptions -fno-strict-aliasing -fshort-wchar -nostdinc -I ./user/xapi/include -I ./user/include -I ./include -Wno-write-strings -MMD -MP")
    n.var("RUST_FLAGS", "$RUST_DIAGNOSTIC_COLOR --edition=2024 --target $rust_target --emit=obj --crate-type lib -C panic=abort -C no-redzone=yes $RUST_OPT_FLAG $RUST_DEBUG_FLAGS -C overflow-checks=off")
    n.var("MBEDTLS_CFLAGS", "-I ./user/include/mbed_compat -I ./third_party/mbedtls-src/include -DMBEDTLS_USER_CONFIG_FILE='\"mbed_compat/xj380_mbedtls_user_config.h\"'")
    n.var("MBEDTLS_CCFLAGS", "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG -Wall -ffreestanding -fno-builtin -m64 -mstackrealign -std=c11 -fno-stack-protector -fno-strict-aliasing -fshort-wchar -nostdinc -I ./user/include/mbed_compat -I ./user/xapi/include -I ./user/include -I ./include -I ./third_party/mbedtls-src/include -DMBEDTLS_USER_CONFIG_FILE='\"mbed_compat/xj380_mbedtls_user_config.h\"' -DMBEDTLS_NO_UDBL_DIVISION -MMD -MP")
    n.var("LITEHTML_INCLUDE_DIRS", "-I ./third_party/litehtml/include -I ./third_party/litehtml/include/litehtml -I ./third_party/litehtml/src -I ./third_party/litehtml/src/gumbo -I ./third_party/litehtml/src/gumbo/include -I ./third_party/litehtml/src/gumbo/include/gumbo")
    n.var("WEBP_INCLUDE_DIRS", "-I ./user/browser/third_party/libwebp")
    n.var("BROWSER_HOSTED_CXXFLAGS", "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG -Wall -std=c++17 -m64 -mstackrealign -fno-stack-protector -fno-strict-aliasing -fno-threadsafe-statics -fno-use-cxa-atexit -ffunction-sections -fdata-sections -I ./user/browser $LITEHTML_INCLUDE_DIRS $WEBP_INCLUDE_DIRS -DLITEHTML_NO_THREADS -MMD -MP")
    n.var("BROWSER_HOSTED_CFLAGS", "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG -Wall -std=c11 -m64 -mstackrealign -fno-stack-protector -fno-strict-aliasing -ffunction-sections -fdata-sections $LITEHTML_INCLUDE_DIRS $WEBP_INCLUDE_DIRS -DNDEBUG -DHAVE_CONFIG_H -MMD -MP")
    n.var("LIBVTERM_CFLAGS", "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG -Wall -ffreestanding -fno-builtin -m64 -mstackrealign -std=c99 -fno-stack-protector -fno-strict-aliasing -fshort-wchar -nostdinc -I ./user/xapi/include -I ./user/include -I ./third_party/libvterm/include -I ./third_party/libvterm/src -MMD -MP")
    kernel_modules.emit_rules(n, provider_base, log_desc)
    n.var("opt", "$OPT_FLAG")
    n.var("rust_opt", "$RUST_OPT_FLAG")
    n.var("diagnostic_color", "$DIAGNOSTIC_COLOR")
    n.var("rust_diagnostic_color", "$RUST_DIAGNOSTIC_COLOR")
    n.var("nasm_flags", "$NASM_FLAGS")
    n.var("asm_flags", "$ASM_FLAGS")
    n.var("c_flags", "$C_FLAGS")
    n.var("cpp_flags", "$CPP_FLAGS")
    n.var("special_cpp_flags", "$SPECIAL_CPP_FLAGS")
    n.var("boot_c_flags", "$BOOT_C_FLAGS")
    n.var("user_cflags", "$USER_CFLAGS")
    n.var("rust_user_flags", "$RUST_FLAGS")
    n.var("mbedtls_cflags", "$MBEDTLS_CFLAGS")
    n.var("mbedtls_ccflags", "$MBEDTLS_CCFLAGS")
    n.var("browser_hosted_cxxflags", "$BROWSER_HOSTED_CXXFLAGS")
    n.var("browser_hosted_cflags", "$BROWSER_HOSTED_CFLAGS")
    n.var("libvterm_cflags", "$LIBVTERM_CFLAGS")
    n.comment("Lowercase aliases above keep rule bodies compatible with older generated graphs.")
    # Browser hosted objects need the toolchain's support libraries.  Record the
    # resolved paths in build.ninja so failures are visible before link time.
    n.var("browser_stdcpp", cmd_output(["g++", "-print-file-name=libstdc++.a"]))
    n.var("browser_supcpp", cmd_output(["g++", "-print-file-name=libsupc++.a"]))
    n.var("browser_libgcc", cmd_output(["g++", "-print-libgcc-file-name"]))
    n.var("browser_libgcc_eh", cmd_output(["g++", "-print-file-name=libgcc_eh.a"]))
    n.var("host_gcc_triple", host_gcc_triple)
    n.line()

    n.comment("RULES - reusable shell commands used by build edges")
    # Rules stay generic; per-target differences are passed as edge variables so
    # command strings do not need to be duplicated for every app/module.
    n.rule(
        "regen",
        "python3 tools/gen_ninja.py --out build.ninja",
        log_desc("GEN", "build.ninja"),
        generator=True,
        restat=True,
    )
    n.rule(
        "refresh_manifest",
        "python3 tools/gen_ninja.py --out build.ninja --fail-if-changed && "
        "mkdir -p $$(dirname $out) && touch $out",
        log_desc("GEN", "refresh build.ninja"),
        generator=True,
        restat=True,
    )
    n.rule("nasm", "mkdir -p $$(dirname $out) && $nasm $nasm_flags $in -o $out", log_desc("ASM", "$in -> $out"))
    n.rule("root_as", "mkdir -p $$(dirname $out) && $cc -mcmodel=large $asm_flags -MF $out.d -c $in -o $out", log_desc("ASM", "$in -> $out"), depfile="$out.d")
    n.rule("root_cc", "mkdir -p $$(dirname $out) && $cc -fno-pic -fno-pie -mcmodel=large $c_flags -MF $out.d -c $in -o $out", log_desc("CC", "$in -> $out"), depfile="$out.d")
    n.rule("root_cxx", "mkdir -p $$(dirname $out) && $cxx -fno-pic -fno-pie -mcmodel=large $cpp_flags -MF $out.d -c $in -o $out", log_desc("CXX", "$in -> $out"), depfile="$out.d")
    n.rule("special_cxx", "mkdir -p $$(dirname $out) && $cxx -fno-pic -fno-pie -mcmodel=large $special_cpp_flags -MF $out.d -c $in -o $out", log_desc("CXX", "$in -> $out"), depfile="$out.d")
    n.rule("gen_config", "tmp=$out.tmp; { echo '#pragma once'; echo '#define CONFIG_KERNEL_BUSYBOX_ALIASES '$${KERNEL_BUSYBOX_ALIASES:-1}; echo '#define CONFIG_KERNEL_BUILTIN_XHCI '$BUILTIN_XHCI; } > $$tmp; if ! cmp -s $$tmp $out; then mv $$tmp $out; else rm -f $$tmp; fi", log_desc("GEN", "$out"))
    n.rule("boot", "mkdir -p $$(dirname $out) && x86_64-w64-mingw32-gcc $boot_c_flags -o $out boot/bootx64.c boot/bootlib.c", log_desc("BOOT", "$out"))
    n.rule("objcopy_bin", "mkdir -p $$(dirname $out) && $objc -I binary -O elf64-x86-64 $bin_input $out", log_desc("OBJCOPY", "$bin_input"))
    n.rule(
        "kernel_link",
        "$ld -z muldefs -T OpenXJ380/linker.ld --static --wrap=malloc --wrap=calloc --wrap=free --wrap=realloc "
        "--wrap=aligned_alloc "
        "-o $out $in",
        log_desc("LD", "$out"),
    )
    n.rule("copy", "mkdir -p $$(dirname $out) && cp -a $in $out", log_desc("CP", "$in -> $out"))
    n.rule("user_cxx_custom", "mkdir -p $$(dirname $out) && $user_cxx $cflags -MF $out.d -c $in -o $out", log_desc("CXX", "$in -> $out"), depfile="$out.d")
    n.rule("user_cc_custom", "mkdir -p $$(dirname $out) && $user_cc $cflags -MF $out.d -c $in -o $out", log_desc("CC", "$in -> $out"), depfile="$out.d")
    n.rule("rust_user", "mkdir -p $$(dirname $out) && $rustc $rust_user_flags $in -o $out", log_desc("RUST", "$in -> $out"))
    n.rule("xapi_cxx", "mkdir -p $$(dirname $out) && $user_cxx $diagnostic_color $opt $DEBUG_FLAG -Wall -ffreestanding -fno-builtin -m64 -mstackrealign -std=c++11 -fno-stack-protector -fno-strict-aliasing -fshort-wchar -nostdinc -I ./user/xapi/include -Wno-write-strings -MMD -MP -MF $out.d -c $in -o $out", log_desc("CXX", "$in"), depfile="$out.d")
    n.rule("xapi_as", "mkdir -p $$(dirname $out) && $user_cc $diagnostic_color $opt $DEBUG_FLAG -Wall -ffreestanding -fno-builtin -m64 -mstackrealign -std=c++11 -fno-stack-protector -fno-strict-aliasing -fshort-wchar -nostdinc -I ./user/xapi/include -Wno-write-strings -MMD -MP -MF $out.d -c $in -o $out", log_desc("ASM", "$in"), depfile="$out.d")
    n.rule("xapi_head", "mkdir -p $$(dirname $out) && $user_cc $diagnostic_color $opt $DEBUG_FLAG -Wall -ffreestanding -fno-builtin -m64 -mstackrealign -std=c++11 -fno-stack-protector -fno-strict-aliasing -fshort-wchar -nostdinc -I ./user/xapi/include -Wno-write-strings -MMD -MP -MF $out.d -c $in -o $out", log_desc("CXX", "start.cpp"), depfile="$out.d")
    n.rule("xapi_headcon", "mkdir -p $$(dirname $out) && $user_cc $diagnostic_color $opt $DEBUG_FLAG -Wall -ffreestanding -fno-builtin -m64 -mstackrealign -std=c++11 -fno-stack-protector -fno-strict-aliasing -fshort-wchar -nostdinc -I ./user/xapi/include -Wno-write-strings -MMD -MP -MF $out.d -c $in -o $out", log_desc("CXX", "constart.cpp"), depfile="$out.d")
    n.rule("user_ld", "$user_ld -Ttext=0x200000 --start-group $in --end-group -o $out", log_desc("LD", "$out"))
    n.rule("host_cc", "mkdir -p $$(dirname $out) && $user_cc $diagnostic_color $HOST_OPT_FLAG $DEBUG_FLAG -Wall -Wextra $in -o $out", log_desc("HOSTLD", "$in"))
    n.rule("mbedtls_cc", "mkdir -p $$(dirname $out) && $user_cc $mbedtls_ccflags -MF $out.d -c $in -o $out", log_desc("CC", "$in -> $out"), depfile="$out.d")
    n.rule("browser_builtins", "mkdir -p $$(dirname $out) && python3 tools/ninja_build.py browser-builtins > $out", log_desc("FIND", "browser builtins"))
    n.rule("link_with_builtins", "$user_ld $ldflags --start-group $in $$(cat out/browser-builtins.path) --end-group -o $out", log_desc("LD", "$out"))
    n.rule("strip_elf_debug", "$objc --strip-debug $in $out", log_desc("OBJCOPY", "$in -> $out"))
    n.rule("browser_hosted_cxx", "mkdir -p $$(dirname $out) && $user_cxx $browser_hosted_cxxflags -MF $out.d -c $in -o $out", log_desc("CXX", "$in -> $out"), depfile="$out.d")
    n.rule("litehtml_cxx", "mkdir -p $$(dirname $out) && $user_cxx $browser_hosted_cxxflags -fexceptions -MF $out.d -c $in -o $out", log_desc("CXX", "$in -> $out"), depfile="$out.d")
    n.rule("litehtml_encodings_cxx", "mkdir -p $$(dirname $out) && $user_cxx $browser_hosted_cxxflags -fexceptions -MF $out.d -c $in -o $out", log_desc("CXX", "$in -> $out"), depfile="$out.d")
    n.rule("browser_hosted_cc", "mkdir -p $$(dirname $out) && $user_cc $browser_hosted_cflags -MF $out.d -c $in -o $out", log_desc("CC", "$in -> $out"), depfile="$out.d")
    n.rule("link_browser", "$user_ld -Ttext=0x200000 -T user/browser/browser_eh_frame.ld --gc-sections --wrap=free --wrap=gumbo_parse_with_options --wrap=gumbo_destroy_output --start-group $in $browser_stdcpp $browser_supcpp $browser_libgcc_eh $browser_libgcc $$(cat out/browser-builtins.path) --end-group -o $out", log_desc("LD", "$out"))
    n.rule("libvterm_cc", "mkdir -p $$(dirname $out) && $user_cc $libvterm_cflags -MF $out.d -c $in -o $out", log_desc("CC", "$in -> $out"), depfile="$out.d")
    n.rule("graphics_kmod_cxx", "mkdir -p $$(dirname $out) && $cxx $kmod_cxxflags -I./include -I./OpenXJ380/include "
           "-I./kmod/gpu/include -I./kmod/gpu -MF $out.d -c $in -o $out", log_desc("CXX", "$in"), depfile="$out.d")
    n.rule("stardust_cxx", "mkdir -p $$(dirname $out) && $user_cxx $cflags -MF $out.d -c $in -o $out", log_desc("CXX", "$in"), depfile="$out.d")
    n.rule("stardust_ld", "mkdir -p $$(dirname $out) && $user_ld -Ttext=0x200000 -e xapi_start $in -o $out", log_desc("LD", "$out"))
    n.rule("python_cmd", "python3 tools/ninja_build.py $cmd", "$desc")
    n.rule("shell_cmd", "$cmd", "$desc")

    n.comment("MANIFEST - regenerate build.ninja before every normal Ninja execution")
    manifest_inputs = [
        f"{provider_base}/tools/kernel_modules.py",
        kernel_modules.GPU_MANIFEST,
        f"{provider_base}/tools/native_rtld.py",
        f"{provider_base}/tools/epf_rtld.py",
        "user/calc/calc.rs",
        "user/busyterm.rs",
        "user/xjver/xjver.rs",
        "user/launcher/launcher.rs",
        "user/launcher/xapi_keys.rs",
        "user/rust_i18n.rs",
        "user/rust_text.rs",
        "user/elfrun/elfrun.cpp",
        "user/msgtest.cpp",
    ]
    # The manifest self-edge only tracks the generator itself.  The forced
    # preflight below checks hand-maintained graph-affecting inputs before every
    # normal build, without making source edits permanently dirty build.ninja.
    n.build(
        "build.ninja",
        "regen",
        ["tools/gen_ninja.py", "tools/gen_i18n.py", "tools/ninja_build.py", "tools/build_guard.py", "tools/kernel_provider.json",
         f"{provider_base}/tools/native_rtld.py", f"{provider_base}/tools/epf_rtld.py",
         f"{provider_base}/tools/kernel_modules.py"],
        use_default_order_only=False,
    )
    # Ninja cannot safely force the build.ninja self-edge every run: that causes
    # manifest regeneration loops.  Instead, every real build edge below waits
    # for this forced preflight.  If the preflight changes build.ninja, it fails
    # before stale graph commands execute; the next `ninja` invocation reads the
    # refreshed graph.
    n.build("always_refresh_manifest", "phony", use_default_order_only=False)
    refresh_stamp = Path("out/.ninja-preflight")
    n.build(
        refresh_stamp,
        "refresh_manifest",
        ["tools/gen_ninja.py", "tools/gen_i18n.py", "tools/ninja_build.py", "tools/build_guard.py", "tools/kernel_provider.json",
         "always_refresh_manifest"],
        implicit=manifest_inputs,
        use_default_order_only=False,
    )
    n.default_order_only = [refresh_stamp]
    n.comment("CORE ARTIFACTS - bootloader, config header, support library, kernel")
    n.build("kernel/build_config.h", "gen_config")

    kernel_objs = root_objects(n, nasm_files, asm_files, c_files, cpp_files)
    kernel_objs += auth_crypto_objects(n)
    boot_headers = find_files("boot/include", (".h",)) + [
        Path("include/efi/root_binding.h"), Path("include/efi/installer_handoff.h"),
        Path("include/efi/boot_gop_probe.h"), Path("include/efi/boot_serial_log.h"),
        Path("include/installer/payloads.h"), Path("kernel/build_settings.h"), Path("kernel/build_config.h"),
    ]
    n.build("out/BOOTX64.efi", "boot", ["boot/bootx64.c", "boot/bootlib.c"], implicit=boot_headers)
    n.build("out/BOOTX64-gop-probe.efi", "boot", ["boot/bootx64.c", "boot/bootlib.c"],
            implicit=boot_headers,
            variables={"boot_c_flags": "$BOOT_C_FLAGS -DXJ_BOOT_GOP_PROBE"})
    n.build("font/hankaku.o", "objcopy_bin", "font/hankaku.bin", variables={"bin_input": "./font/hankaku.bin"})
    n.build(
        "graphics/logo/xj380_2.o",
        "objcopy_bin",
        "graphics/logo/xj380_2.png",
        variables={"bin_input": "./graphics/logo/xj380_2.png"},
    )
    kernel_draw_obj       = Path("out/special/graphics_draw.o")
    kernel_draw_sheet_obj = Path("out/special/graphics_draw_sheet.o")
    kernel_font_obj       = Path("out/special/font.o")
    n.build(kernel_draw_obj, "graphics_kmod_cxx", "graphics/draw.cpp")
    n.build(kernel_draw_sheet_obj, "graphics_kmod_cxx", "graphics/draw_sheet.cpp")
    n.build(kernel_font_obj, "graphics_kmod_cxx", "font/font.cpp")
    n.build(
        "out/kernel.krl",
        "kernel_link",
        kernel_objs
        + [
            kernel_draw_obj,
            kernel_draw_sheet_obj,
            kernel_font_obj,
            Path("font/hankaku.o"),
            Path("graphics/logo/xj380_2.o"),
            Path("liballoc-x86_64.a"),
        ],
        implicit=["OpenXJ380/linker.ld"],
    )

    n.comment("USERLAND, KMODS, AND STARDUSTUI - first-class ELF/module outputs")
    core_objs, start_obj, constart_obj, xapi_liballoc = xapi(n)
    user_targets = user_apps(n, core_objs, start_obj, constart_obj, xapi_liballoc, rust_libs)
    rtld_spec = importlib.util.spec_from_file_location("native_rtld", ROOT / provider_base / "tools/native_rtld.py")
    rtld_module = importlib.util.module_from_spec(rtld_spec)
    rtld_spec.loader.exec_module(rtld_module)
    native_rtld_targets = rtld_module.emit(n, provider_base)
    native_rtld_targets += rtld_module.emit_debug_demo(n, dependencies=[Path("out/i18n/catalog.h")])
    native_rtld_targets += rtld_module.emit_xapi(
        n, provider_base, product=True, extra_sources=("xi18n", "xlanguage", "xdropdown", "xtext"),
        extra_dependencies=[Path("out/i18n/catalog.h")])
    epf_rtld_spec = importlib.util.spec_from_file_location("epf_rtld", ROOT / provider_base / "tools/epf_rtld.py")
    epf_rtld_module = importlib.util.module_from_spec(epf_rtld_spec)
    epf_rtld_spec.loader.exec_module(epf_rtld_module)
    epf_rtld_targets = epf_rtld_module.emit(n, provider_base)
    kmod_targets = kmods(n, kernel_modules, provider_base)
    stardust_targets = stardust(n, core_objs, start_obj, xapi_liballoc)
    # A deliberately Linux/glibc userspace DSO for the optional stock JDK.
    # It is never linked into the freestanding kernel or XAPI applications.
    n.rule("jdk17_compat", "mkdir -p $$(dirname $out) && $cc -shared -fPIC -O2 -Wall -Wextra -Werror "
           "-Wl,-z,relro,-z,now -o $out $in", log_desc("CC", "$out"))
    jdk_compat = Path("out/jdk17/libxj380jdk17.so")
    n.build(jdk_compat, "jdk17_compat", "user/jdk17/compat.c")

    n.comment("EPF - explicit native companion outputs; normal all/image targets retain their ELF paths")
    epf_converter = Path(provider_base) / "tools/elf_to_epf.py"
    n.rule("elf_to_epf", f"python3 {epf_converter.as_posix()} $in --output $out", log_desc("GEN", "$out"))
    for target in user_targets:
        if target.suffix == ".elf":
            n.build(target.with_suffix(".epf"), "elf_to_epf", target, implicit=[epf_converter])
    phony(n, "epf", [Path("out/shell.epf")])

    # The loader reads the entire ELF. Keep DWARF on the host, where it is useful.
    browser_runtime = Path("out/browser-runtime.elf")
    n.build(browser_runtime, "strip_elf_debug", "out/browser.elf")

    n.comment("PHONY TARGETS - compatibility names for common build workflows")
    all_deps = ([Path("out/BOOTX64.efi"), Path("out/kernel.krl")] + user_targets + native_rtld_targets + epf_rtld_targets +
                kmod_targets + stardust_targets + [browser_runtime, jdk_compat])
    phony(n, "all", all_deps)
    phony(n, "build_xapi", core_objs + [start_obj, constart_obj, xapi_liballoc])
    phony(n, "stardustui.examples.copy", stardust_targets)
    phony(n, "kmods", kmod_targets)

    n.comment("IMAGE AND UTILITY TARGETS - delegate staging/run helpers to tools/ninja_build.py")
    terminal_runtime_inputs = [
        "tools/node_runtime.py", "tools/node_runtime.lock.json",
        "resources/nodejs24/smoke.js", "resources/nodejs24/http.js",
        "resources/nodejs24/npm-network.js", "resources/nodejs24/npm/package.json",
        "resources/nodejs24/npm/verify.js", "resources/nodejs24/npm/lifecycle.js",
        "resources/nodejs24/express/package.json", "resources/nodejs24/express/package-lock.json",
        "resources/nodejs24/express/server.js", "resources/nodejs24/express/verify-deps.js",
        "resources/nodejs24/express/lifecycle.js", "resources/nodejs24/express/public/hello.txt",
        "resources/nodejs24/express/environment.js",
        "tools/terminal_runtime.py", "tools/elf_runtime.py", "tools/terminal_runtime.lock.json",
        "resources/busyterm/bashrc", "resources/apps/busybox",
        "tools/jdk_runtime.py", "tools/jdk_runtime.lock.json", "resources/jdk17/java17", "resources/jdk17/javac17",
        "resources/jdk17/HelloWorld.java", "resources/jdk17/jar17", "resources/jdk17/jdk17-regression",
        "resources/jdk17/jdk17-service-regression", "tools/maven_runtime.py",
        "resources/maven17/runtime.lock.json", "resources/maven17/mvn17", "resources/maven17/SOURCE.md",
        "resources/maven17/jdk17-maven-regression",
        "tools/minecraft_runtime.py", "resources/minecraft17/runtime.lock.json",
        "resources/minecraft17/minecraft17", "resources/minecraft17/SOURCE.md",
        "tools/minecraft_client_profile.py", "tools/minecraft_client_runtime.py", "tools/minecraft_system_runtime.py",
        "tools/x11_runtime.py", "tools/x11_runtime.lock.json", "tools/vscode_graphics_runtime.py",
        "tools/x11_glx_runtime.py", "tools/x11_glx_runtime.lock.json", "resources/linux-gui/X11_GLX_SOURCE.md",
        "tools/lwjgl_runtime.py", "tools/lwjgl_runtime.lock.json", "resources/linux-gui/LWJGL_SOURCE.md",
        "integration/mesa-minecraft-virgl/audio/oss_xaudio.c", "integration/mesa-minecraft-virgl/audio/alsoft.conf",
        "include/xaudio.h",
        *sorted(path.relative_to(ROOT).as_posix()
                for path in (ROOT / "resources/minecraft-client17").glob("*") if path.is_file()),
        *sorted(path.relative_to(ROOT).as_posix()
                for path in (ROOT / "resources/jdk17/service").rglob("*") if path.is_file()),
        *sorted(path.relative_to(ROOT).as_posix()
                for path in (ROOT / "resources/maven17/project").rglob("*") if path.is_file()),
        *sorted(path.relative_to(ROOT).as_posix()
                for path in (ROOT / "resources/jdk17/regression").rglob("*") if path.is_file()),
    ]
    wine_inputs = ["tools/wine_runtime.py", "tools/wine_runtime.lock.json",
                   "tools/wine_x11.py", "tools/x11_glx_runtime.py", "tools/x11_glx_runtime.lock.json",
                   "tools/vscode_graphics_runtime.py",
                   "tools/terminal_runtime.py", "tools/terminal_runtime.lock.json",
                   "tools/x11_runtime.py", "tools/x11_runtime.lock.json", "tools/elf_runtime.py"]
    wine_desktop_inputs = [*wine_inputs, "tools/wine_console.sh", "tools/wine_gui.sh", "resources/linux-gui/fonts.conf"]
    complete_inputs = list(dict.fromkeys([*terminal_runtime_inputs, *wine_desktop_inputs]))
    n.comment("VDISK_FS is read at packaging time: ext4 root + FAT32 ESP by default; FAT32 selects all-FAT32.")
    # Image creation, QEMU launch, formatting, and graph reporting stay in the
    # helper script because they are imperative workflows rather than compile
    # edges.  Ninja still tracks their visible target names here.
    n.build(
        ["vdisk", "XJ380.img"],
        "python_cmd",
        all_deps,
        implicit=["resources/activept.cfk", "resources/星星点灯.mp3", f"{provider_base}/tools/make_disk_image.py",
                  "docs/GRAPHICS_PERFORMANCE.md", *terminal_runtime_inputs],
        variables={"cmd": "vdisk", "desc": log_desc("VDISK", "XJ380.img"), "pool": "console"},
    )
    n.build(
        "complete",
        "python_cmd",
        all_deps,
        implicit=["resources/activept.cfk", "resources/星星点灯.mp3", f"{provider_base}/tools/make_disk_image.py",
                  "docs/GRAPHICS_PERFORMANCE.md", *complete_inputs],
        variables={"cmd": "complete", "desc": log_desc("VDISK", "complete XJ380.img"), "pool": "console"},
    )
    # No asset paths or image destinations enter the graph. This local-only
    # task reads them at execution time and writes no file named gtavc.img here.
    n.build(
        "gtavc.img",
        "python_cmd",
        all_deps,
        implicit=["tools/gtavc_image.py", "tools/gtavc_runtime.py", "tools/gtavc_engine.py", "tools/gtavc_deps.py",
                  "tools/gtavc_deps.lock.json", "integration/gtavc/gtavc", "integration/gtavc/gtavc.desktop",
                  f"{provider_base}/tools/make_disk_image.py",
                  *terminal_runtime_inputs],
        variables={"cmd": "gtavc-image", "desc": log_desc("VDISK", "local Vice City image"), "pool": "console"},
    )
    # Only the opt-in test disk needs the Windows cross-compiler and probes.
    n.build("wine-fetch", "python_cmd", implicit=wine_inputs,
            variables={"cmd": "wine-fetch", "desc": log_desc("FETCH", "Wine x64 runtime"), "pool": "console"})
    for target in ("wine-image", "wine"):
        n.build(
            target, "python_cmd", all_deps,
            implicit=[*wine_desktop_inputs,
                      "tests/wine_hello.c", "tests/wine_abi.c", "tests/test_wine_abi.py",
                      "tests/fd_offsets.py", "resources/busyterm/bashrc",
                      "resources/apps/busybox", f"{provider_base}/tools/make_disk_image.py"],
            variables={"cmd": target, "desc": log_desc("WINE", target), "pool": "console"},
        )
    # Local desktop images are opt-in. Fetching archives is separate from offline packaging.
    for app, label, extra in (("firefox", "Firefox", ["integration/firefox/index.html"]), ("qq", "QQ", [])):
        runtime_inputs = [f"tools/{app}_runtime.py", f"tools/{app}_runtime.lock.json",
                          "tools/linux_desktop_runtime.py", "tools/vscode_graphics_runtime.lock.json",
                          *terminal_runtime_inputs]
        n.build(
            f"{app}-fetch", "python_cmd", implicit=runtime_inputs,
            variables={"cmd": f"{app}-fetch", "desc": log_desc("FETCH", f"{label} runtime"), "pool": "console"},
        )
        for target in (f"{app}-image", app):
            n.build(
                target, "python_cmd", all_deps,
                implicit=[*runtime_inputs, "tools/linux_ime.py", "user/linux_gui/im-xj380.c",
                          "user/xapi/include/ime_utf8.h", f"integration/{app}/{label}.desktop",
                          f"integration/{app}/{label}.jlo",
                          *extra, f"{provider_base}/tools/make_disk_image.py", "resources/vscode-acceptance/libudev.so.1",
                          "resources/linux-gui/fonts.conf", "resources/linux-gui/mime/magic",
                          "resources/linux-gui/mime/globs2", "resources/linux-gui/mime/types"],
                variables={"cmd": target, "desc": log_desc(app.upper(), target), "pool": "console"},
            )
    n.build(
        "vscode",
        "python_cmd",
        all_deps,
        implicit=["tools/vscode_runtime.py", "tools/vscode_runtime.lock.json", "tools/vscode_graphics_runtime.py",
                  "tools/vscode_graphics_runtime.lock.json", f"{provider_base}/tools/make_disk_image.py",
                  "resources/vscode-acceptance/libudev.so.1",
                  "resources/linux-gui/fonts.conf", "resources/linux-gui/mime/magic",
                  "resources/linux-gui/mime/globs2", "resources/linux-gui/mime/types"],
        variables={"cmd": "vscode", "desc": log_desc("VSCODE", "local image + desktop"), "pool": "console"},
    )
    n.build(
        ["usb.img", "XJ380-USB.img"],
        "python_cmd",
        all_deps,
        implicit=["tools/make_usb_image.py", "tools/prepare_nvidia_firmware.py", f"{provider_base}/tools/make_disk_image.py",
                  "docs/USB_BOOT.md", "resources/activept.cfk", *terminal_runtime_inputs],
        variables={"cmd": "portable-usb", "desc": log_desc("VDISK", "XJ380-USB.img"), "pool": "console"},
    )
    n.build(
        ["installer.system.stage", "out/system-payload.pak",
         str(Path(os.environ.get("INSTALLER_BOOT_ROOT", "out/installer-boot")) / "EFI/XJ380/BOOTX64.EFI"),
         str(Path(os.environ.get("INSTALLER_BOOT_ROOT", "out/installer-boot")) / "EFI/XJ380/kernel.krl")],
        "python_cmd",
        all_deps,
        implicit=["resources/activept.cfk", "resources/星星点灯.mp3", "docs/GRAPHICS_PERFORMANCE.md",
                  *complete_inputs],
        variables={"cmd": "installer-system-stage --installer-fs $installer_fs",
                   "desc": log_desc("STAGE", "installer system")},
    )
    n.build(
        ["installer.root.stage", "out/installer-root.pak"],
        "python_cmd",
        all_deps,
        implicit=["resources/activept.cfk", "resources/星星点灯.mp3"],
        variables={"cmd": "installer-root-stage", "desc": log_desc("STAGE", "installer root")},
    )
    installer_inputs = ["tools/make_installer_iso.sh", "tools/check_installer_payloads.py",
                        "tools/make_installer_stream_index.py", "tools/make_pak.py", "tools/wine_installer.py",
                        "include/efi/installer_handoff.h", "include/installer/stream_index.h",
                        "include/installer/root_limits.h"]
    n.build(
        ["installer.iso", "XJ380-installer.iso"],
        "python_cmd",
        ["installer.system.stage", "installer.root.stage"],
        implicit=installer_inputs,
        variables={"cmd": "installer-iso", "desc": log_desc("ISO", "XJ380-installer.iso")},
    )
    # Both payloads and the boot tree are private to this packaging command.
    n.build(
        ["wine-installer-iso", "XJ380-installer-wine.iso"], "python_cmd", all_deps,
        implicit=[*installer_inputs, *complete_inputs, "resources/activept.cfk",
                  "resources/星星点灯.mp3", "docs/GRAPHICS_PERFORMANCE.md"],
        variables={"cmd": "wine-installer-iso", "desc": log_desc("ISO", "XJ380-installer-wine.iso"),
                   "pool": "console"},
    )
    n.build(["vmdk", "XJ380.vmdk"], "python_cmd", ["complete"], variables={"cmd": "vmdk", "desc": log_desc("VMDK", "XJ380.vmdk")})
    n.build("run", "python_cmd", ["vdisk"], variables={"cmd": "run", "desc": log_desc("RUN", "QEMU"), "pool": "console"})
    n.build("run-complete", "python_cmd", ["complete"], variables={"cmd": "run", "desc": log_desc("RUN", "complete QEMU"), "pool": "console"})
    n.build("justrun", "python_cmd", variables={"cmd": "run", "desc": log_desc("RUN", "QEMU"), "pool": "console"})
    n.build("prepare", "python_cmd", variables={"cmd": "prepare", "desc": log_desc("PREP", "root")})
    n.build("installer.prepare", "python_cmd", variables={"cmd": "installer-prepare", "desc": log_desc("PREP", "installer root")})
    n.build("stage.selfhost-user", "python_cmd", variables={"cmd": "stage-selfhost-user", "desc": log_desc("STAGE", "selfhost user")})
    n.build("stage.linux-compat", "python_cmd", variables={"cmd": "stage-linux-compat", "desc": log_desc("STAGE", "linux compat")})
    n.build("format", "python_cmd", variables={"cmd": "format", "desc": log_desc("FMT", "sources")})
    n.build("check", "python_cmd", variables={"cmd": "check", "desc": log_desc("CHECK", "sources")})
    n.build("gen.clangd", "python_cmd", variables={"cmd": "gen-clangd", "desc": log_desc("GEN", "clangd")})
    n.build("size", "python_cmd", variables={"cmd": "size", "desc": log_desc("SIZE", "report")})
    n.build("check.tools", "python_cmd", variables={"cmd": "check-tools", "desc": log_desc("CHECK", "tools")})
    n.build("graph", "python_cmd", variables={"cmd": "graph", "desc": log_desc("GRAPH", "out/build-graph.dot")})
    n.build("clean.clangd", "shell_cmd", variables={"cmd": "rm -f .clangd boot/.clangd", "desc": log_desc("CLEAN", "clangd")})
    n.build("clean", "python_cmd", variables={"cmd": "clean", "desc": log_desc("CLEAN", "build outputs")})
    n.build("reconfigure", "regen", ["tools/gen_ninja.py", "tools/ninja_build.py"])
    n.line("default all")

    output = Path(args.out)
    changed = write_if_changed(output, "\n".join(n.lines) + "\n")
    if changed and args.fail_if_changed:
        raise SystemExit("build.ninja was refreshed; rerun ninja so it can load the updated graph")


if __name__ == "__main__":
    main()
