#!/usr/bin/env python3
"""Reproduce the delivered v13/v14 poll/alpha factorial without the dirty tree.

Only a bounded source subset is exported; no image, package or build output is
overwritten. The native command model is not an Intel performance measurement.
Host alpha timings are reported separately from the model's virtual clock.
"""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
V13 = "4721a867ce995b52583a5d3b259355b749e58ad4"
V14 = "bb7326101c8e03e4876efb0d317e8a96525118e9"
COMMON = "282b8407eb0af635548eedb4b98fe0d80fba87da"
GPU = "kmod/graphics/gpu/"
MATRIX = {"A": (13, 13), "B": (14, 13), "C": (13, 14), "D": (14, 14)}


def git(*args, repo=ROOT):
    return subprocess.check_output(["git", *args], cwd=repo, stderr=subprocess.PIPE)


def export(revision, paths, destination, repo=ROOT):
    data = git("archive", revision, *paths, repo=repo)
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        for entry in archive:
            path = Path(entry.name)
            if path.is_absolute() or ".." in path.parts:
                raise ValueError(entry.name)
            if entry.isfile():
                output = destination / path
                output.parent.mkdir(parents=True, exist_ok=True)
                output.write_bytes(archive.extractfile(entry).read())


def bounds(text, signature):
    start = text.index(signature)
    opening = text.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return start, end


def replace_once(text, old, new):
    assert text.count(old) == 1, (old, text.count(old))
    return text.replace(old, new)


def instrument_alpha(text, version):
    # Count complete pixels examined, not cacheline traffic. Counting at row
    # boundaries avoids adding an out-of-line call to each pixel load.
    marker = "    {\n        opaque"
    at = text.index(marker, text.index("if (changed || slot->view_width"))
    text = text[:at] + text[at:].replace("    {\n", "    {\n        AblationAlphaScope measurement;\n", 1)
    if version == 13:
        text = replace_once(text, "for (uint32_t x = 0; x < view.desc.width; ++x)",
                            "uint32_t x = 0;\n            for (; x < view.desc.width; ++x)")
        text = replace_once(text, "                    break;\n                }\n        }",
                            "                    break;\n                }\n"
                            "            measurement.pixels += x + (x < view.desc.width ? 1 : 0);\n        }")
        # The common v14 header adds one cached bool and two stats fields.
        # Keep this superset ABI for all four binaries; v13 never uses culling.
        text = replace_once(text, "desc, bytes, 0, 0, false};", "desc, bytes, 0, 0, false, false};")
    else:
        text = replace_once(text, "            if (x < view.desc.width && (opaque || transparent))",
                            "            measurement.pixels += x;\n"
                            "            if (x < view.desc.width && (opaque || transparent))")
        text = replace_once(text, "                opaque      &= input[x * 4 + 3] == 255;",
                            "                ++measurement.pixels;\n                opaque      &= input[x * 4 + 3] == 255;")
    return '#include "ablation_hooks.h"\n' + text


def parse(output):
    rows = []
    for line in output.splitlines():
        if line.startswith(("POLL_MODEL ", "ABLATION_")):
            row = dict(re.findall(r"(\w+)=([^\s]+)", line))
            rows.append({"kind": line.split()[0], **{
                key: int(value) if value.isdecimal() else value for key, value in row.items()}})
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--repeats", type=int, default=3)
    args = parser.parse_args()
    if (ROOT / ".dontclean").exists():
        raise SystemExit("Workspace .dontclean exists")
    if args.repeats < 1 or args.repeats > 10:
        parser.error("repeats must be 1..10")
    output = args.artifact_dir.resolve()
    output.mkdir(parents=True, exist_ok=False)
    report = {"status": "RUNNING", "base": V14, "control": V13, "common": COMMON,
              "scope": "historical native command/pixel model plus host alpha timing; not physical input latency",
              "variants": {}, "repeats": args.repeats}
    (output / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    assert git("rev-parse", V14 + ":OpenXJ380").decode().strip() == COMMON
    assert git("rev-parse", V13 + ":OpenXJ380").decode().strip() == COMMON
    inputs = ["include", GPU.rstrip("/"), "kernel/graphics2d",
              "tests/intel_skylake_device_harness.cpp", "tests/graphics_perf_disabled.cpp"]
    fixture_names = ("intel_input_ablation_harness.cpp", "intel_input_ablation_hooks.h")
    for name in ("run_intel_input_ablation.py", *fixture_names):
        shutil.copy2(ROOT / "tests" / name, output / name)
    env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"}
    try:
        with tempfile.TemporaryDirectory(prefix="xj380-v13-v14-", dir="/tmp") as temporary:
            source = Path(temporary) / "source"
            export(V14, inputs, source)
            export(COMMON, ["include"], source / "OpenXJ380", repo=ROOT / "OpenXJ380")
            harness_path = source / "tests/intel_skylake_device_harness.cpp"
            harness = harness_path.read_text()
            _, end = bounds(harness, "int main(int argc, char **argv)")
            harness = harness[:end - 1] + "    return 0;\n" + harness[end - 1:]
            harness = replace_once(harness, "assert(d.group_posts - posts_before <= 5);",
                                   "assert(d.group_posts - posts_before <= (POLL_VERSION == 14 ? 5U : 65U));")
            harness = replace_once(harness, "assert(d.group_posts - posts <= 4);",
                                   "assert(d.group_posts - posts <= (POLL_VERSION == 14 ? 4U : 64U));")
            harness_path.write_text(harness)
            shutil.copy2(ROOT / "tests" / fixture_names[0], source / "tests" / fixture_names[0])
            shutil.copy2(ROOT / "tests" / fixture_names[1], source / GPU / "ablation_hooks.h")
            hashes = {str(p.relative_to(source)): hashlib.sha256(p.read_bytes()).hexdigest()
                      for p in sorted(source.rglob("*")) if p.is_file()}
            (output / "input-sha256.json").write_text(json.dumps(hashes, indent=2) + "\n")
            common_sources = [source / GPU / name for name in (
                "intel_skylake_device.cpp", "intel_skylake_ring.cpp", "intel_skylake_display.cpp",
                "intel_skylake_cursor.cpp", "intel_memory.cpp", "intel_skylake_compute.cpp",
                "intel_skylake_render.cpp", "intel_command.cpp")]
            common_sources += [source / "tests/graphics_perf_disabled.cpp"]
            common_sources += [source / "kernel/graphics2d" / name
                               for name in ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")]
            binaries = {}
            for label, (poll, alpha) in MATRIX.items():
                base = git("show", V14 + ":" + GPU + "intel_skylake_backend.cpp").decode()
                control = git("show", V13 + ":" + GPU + "intel_skylake_backend.cpp").decode()
                signature = "G2DStatus SkylakeBackend::poll(void *context"
                start, end = bounds(base, signature)
                first, last = bounds(control, signature)
                if poll == 13:
                    base = base[:start] + control[first:last] + base[end:]
                start, end = bounds(base, signature)
                opening = base.index("{", start)
                base = base[:opening + 1] + "\n    AblationPollScope measurement;" + base[opening + 1:]
                backend = source / GPU / (label + "_backend.cpp")
                backend.write_text('#include "ablation_hooks.h"\n' + base)
                compositor = source / GPU / (label + "_compositor.cpp")
                original = git("show", (V13 if alpha == 13 else V14) + ":" + GPU + "managed_compositor.cpp").decode()
                compositor.write_text(instrument_alpha(original, alpha))
                shutil.copy2(backend, output / backend.name)
                shutil.copy2(compositor, output / compositor.name)
                report["variants"][label] = {"poll": poll, "alpha": alpha, "runs": []}
                for mode in ("checked", "timed"):
                    binary = Path(temporary) / (label + "-" + mode)
                    command = ["g++", "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
                               "-fno-builtin", "-fno-pie", "-no-pie", "-DALPHA_VERSION=" + str(alpha),
                               "-DPOLL_VERSION=" + str(poll),
                               "-I", str(source / GPU), "-idirafter", str(source / "include"),
                               "-idirafter", str(source / "OpenXJ380/include"),
                               str(source / "tests" / fixture_names[0]), str(backend), str(compositor),
                               *(str(p) for p in common_sources),
                               "-Wl,--wrap=g2d_register_driver3", "-Wl,--wrap=g2d_register_display", "-o", str(binary)]
                    if mode == "checked":
                        command[1:1] = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
                    with (output / (label + "-" + mode + "-build.log")).open("w") as log:
                        subprocess.run(command, cwd=source, check=True, timeout=150, stdout=log, stderr=log)
                    binaries[label, mode] = binary
                print("compiled", label, flush=True)
            # Identical inputs in a balanced order; do not interleave timed
            # programs with compiler work or sanitizer-instrumented execution.
            for label in MATRIX:
                result = subprocess.run([binaries[label, "checked"], "--checked"], timeout=120,
                                        capture_output=True, text=True, env=env)
                (output / (label + "-checked.log")).write_text(result.stdout + result.stderr)
                result.check_returncode()
                report["variants"][label]["checked"] = parse(result.stdout)
                print("checked", label, flush=True)
            for repeat in range(args.repeats):
                for label in ("ABCD" if repeat % 2 == 0 else "DCBA"):
                    result = subprocess.run([binaries[label, "timed"]], timeout=120,
                                            capture_output=True, text=True, env=env)
                    (output / (label + "-" + str(repeat) + ".log")).write_text(result.stdout + result.stderr)
                    result.check_returncode()
                    rows = parse(result.stdout)
                    assert len([r for r in rows if r["kind"] == "ABLATION_ALPHA"]) >= 6
                    report["variants"][label]["runs"].append(rows)
                    print("measured", label, repeat, flush=True)
            report["status"] = "PASS"
    except BaseException as error:
        report.update(status="FAIL", error=str(error))
        raise
    finally:
        (output / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print("PASS", output, flush=True)


if __name__ == "__main__":
    main()
