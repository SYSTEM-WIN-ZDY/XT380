#!/usr/bin/env python3
"""Check native desktop GPU evidence from one XJ380 boot and one GFXPERF G run."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import zipfile


VENDORS = {"nvidia-open": "10de:", "intel-gen95": "8086:", "vega10": "1002:"}
VEGA10_DISPLAY_IDS = frozenset(("1002:6861", "1002:6863", "1002:6868", "1002:687f"))
MODULE = "XJ380USB/system/mod/graphics.sys"
GFXPERF = "XJ380USB/apps/gfxperf/gfxperf.elf"
KERNEL = "XJ380-KERNEL/system/kernel.krl"
ROOT_BINDING = "XJ380-KERNEL/EFI/XJ380/root.bin"
KERNEL_PROOF_PREFIX = "ROOT: verified FAT32 kernel "
IDENTITY = re.compile(r"boot_id=([0-9a-f]{32}) module_build_id=([0-9a-f]{40})$")
FIELD = re.compile(r"\b([a-z][a-z0-9_-]*)=(\S+)")
SERIAL_PREFIX = re.compile(r"^\[xapi-serial task=gfxperf ptr=[^]]+\] ")
RENDER_FENCE = re.compile(r"^render-fence\s+(\d+)(?:\s+\S+){4}\s+(\d+)/(\d+)$")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def read_bundle(path, profile):
    with zipfile.ZipFile(path) as bundle:
        manifest = json.loads(bundle.read("manifest.json"))
        build_id = manifest["module_build_id"]
        evidence_version = manifest.get("native_log_evidence_version", 1)
        if evidence_version not in range(1, 15):
            raise ValueError("Unsupported native log evidence version")
        if not re.fullmatch(r"[0-9a-f]{40}", build_id) or profile not in manifest["profiles"]:
            raise ValueError("Package manifest does not identify this profile and module")
        hashes = {name: digest(bundle.read(name)) for name in (MODULE, GFXPERF, f"configs/{profile}.conf")}
        kernel_proof = None
        if evidence_version >= 13:
            kernel = bundle.read(KERNEL)
            binding = bundle.read(ROOT_BINDING)
            if len(binding) != 96 or binding[:16] != struct.pack("<8sII", b"XJROOT01", 2, 96):
                raise ValueError("Packaged root binding is not the FAT32 USB format")
            # The bootloader checks the checksum of the loaded kernel. Read
            # that same descriptor here and bind it to the ZIP member hashes.
            kernel_proof = struct.unpack_from("<QI", binding, 80)
            manifest_kernel = manifest["kernel_update"]
            manifest_binding = manifest_kernel["root_binding"]
            hashes.update({KERNEL: digest(kernel), ROOT_BINDING: digest(binding)})
            if (not kernel or kernel_proof != (len(kernel), manifest_binding["kernel_crc32c"])
                    or manifest_binding["kernel_bytes"] != len(kernel)
                    or manifest_kernel["payload"] != KERNEL or manifest_binding["payload"] != ROOT_BINDING
                    or manifest_kernel["sha256"] != hashes[KERNEL]
                    or manifest_binding["sha256"] != hashes[ROOT_BINDING]):
                raise ValueError("Packaged kernel and root binding differ from their manifest")
        if any(manifest["files"].get(name) != sha for name, sha in hashes.items()):
            raise ValueError("Packaged file hash differs from its manifest")
    return build_id, hashes, evidence_version, kernel_proof


def messages(lines, prefix):
    return [(i, dict(FIELD.findall(line))) for i, line in enumerate(lines) if line.startswith(prefix)]


def numbers(values, names, base=10):
    try:
        return {name: int(values[name], base) for name in names}
    except (KeyError, ValueError):
        return None


def same_values(values, **expected):
    return all(values.get(key) == value for key, value in expected.items())


def add_check(checks, name, result, evidence=None):
    check = {"status": "missing" if result is None else "pass" if result else "fail"}
    if evidence is not None:
        check["evidence"] = evidence
    checks[name] = check


def boot_identity(lines):
    return {match.groups() for line in lines if line.startswith("graphics timing: ")
            and (match := IDENTITY.search(line))}


def last_message(lines, prefix, **match):
    return next((fields for _, fields in reversed(messages(lines, prefix)) if same_values(fields, **match)), None)


def check_status(checks, name, fields, **proof):
    add_check(checks, name, None if fields is None else same_values(fields, status="0", **proof), fields)


def check_output_copy(checks, name, lines, prefix, mode, transfer, size, sampled):
    first = last_message(lines, prefix + "first-present ", mode=mode, transfer=transfer)
    if first is None:
        add_check(checks, name, None)
        return
    matches = same_values(first, status="0") and f"{first.get('width')}x{first.get('height')}" == size
    if sampled:
        counts = numbers(first, ("regions", "samples"))
        region_limit = 16 if mode == "scanout" else 8
        matches = matches and bool(counts and 0 < counts["regions"] <= region_limit
                                   and 0 < counts["samples"] <= 128 * counts["regions"])
    add_check(checks, name, matches, first)


def check_backend(checks, profile, pci, size, serial, graphics, evidence_version):
    sampled_output = evidence_version >= 10
    if profile == "intel-gen95":
        selected = last_message(serial, "gpu desktop: gen95 selected ")
        add_check(checks, "gen95_device_selected", None if selected is None else selected.get("id") == pci, selected)
        for name, prefix in (("intel_copy_self_test", "gpu skylake: Gen9 BCS self-test "),
                             ("intel_render_self_test", "gpu skylake: Gen9 Execlists exact-pixel self-test ")):
            check_status(checks, name, last_message(serial, prefix))
        check_status(checks, "renderer_registered",
                     last_message(serial, "gpu desktop: init ", step="driver-register"))
        check_status(checks, "gen95_initialized", last_message(serial, "gpu desktop: init ", step="gen95-initialize"))
        restarts = messages(serial, "gpu intel gen9.5: acceleration restart ")
        if restarts:
            index, display = restarts[-1]
            check_status(checks, "display_registered", display)
            mode, transfer = display.get("mode"), display.get("transfer")
            valid_modes = (("scanout", "bcs"), ("gop", "bcs"), ("gop", "cpu"))
            add_check(checks, "display_transfer", (mode, transfer) in valid_modes, display)
            if sampled_output and transfer == "bcs" and mode in ("scanout", "gop"):
                name = "intel_scanout_pixels" if mode == "scanout" else "intel_gop_device_copy"
                check_output_copy(checks, name, serial[index + 1:], "gpu intel gen9.5: ", mode, transfer, size,
                                  sampled=True)
            return
        gop = last_message(serial, "gpu intel gen9.5: display-register ", mode="gop")
        if gop:
            check_status(checks, "display_registered", gop)
            transfer = gop.get("transfer")
            if sampled_output:
                add_check(checks, "display_transfer", transfer in ("bcs", "cpu"), gop)
            if transfer == "bcs":
                check_output_copy(checks, "intel_gop_device_copy", serial if sampled_output else graphics,
                                  "gpu intel gen9.5: ", "gop", transfer, size, sampled_output)
        else:
            check_status(checks, "display_registered", last_message(serial, "gpu desktop: init ", step="display-register"))
            if sampled_output:
                check_output_copy(checks, "intel_scanout_pixels", serial, "gpu intel gen9.5: ",
                                  "scanout", "bcs", size, sampled=True)
        return

    tag = "nvidia" if profile == "nvidia-open" else "amd"
    prefix = f"gpu {tag}: "
    registered = last_message(serial, prefix, stage="driver-register")
    check_status(checks, "renderer_registered", registered, id=pci)
    address = registered.get("pci") if registered else None
    stages = ("gsp-static-info", "copy-readback", "gr-readback") if tag == "nvidia" else ("mec-readback",)
    for stage in stages:
        fields = last_message(serial, prefix, stage=stage, id=pci, pci=address)
        detail = {"detail": "0x800"} if stage in ("gr-readback", "mec-readback") else {}
        check_status(checks, stage, fields, **detail)
    batches = last_message(serial, prefix + ("copy engine=" if tag == "nvidia" else "completed_batches="))
    words = "1024" if tag == "nvidia" else "2048"
    add_check(checks, "self_test_pixels", None if batches is None else
              same_values(batches, completed_batches="2", verified_words=words), batches)
    modes = ("console", "hybrid") if tag == "nvidia" else ("dce", "gop")
    display = last_message(serial, prefix + "display-register ")
    output_graphics = graphics
    if tag == "amd":
        restart = last_message(serial, prefix + "acceleration restart ")
        if restart is not None:
            display = restart
            matches = [i for i, fields in messages(graphics, prefix + "acceleration restart ")
                       if same_values(fields, **restart)]
            output_graphics = graphics[matches[-1] + 1:] if matches else []
    add_check(checks, "display_registered",
              None if display is None else display.get("mode") in modes and display.get("status") == "0", display)
    if tag == "nvidia":
        if display and "attempt" in display:
            # Both streams record the same display-worker registration. Its
            # first frame may use a different mode after checking the binding.
            registrations = messages(graphics, prefix + "display-register ")
            output_graphics = []
            if registrations:
                index, companion = registrations[-1]
                if same_values(companion, **display):
                    output_graphics = graphics[index + 1:]
        first = last_message(output_graphics, prefix + "first-present ")
        add_check(checks, "nvidia_scanout_pixels", None if first is None else
                  first.get("mode") in modes and same_values(first, stage="scanout-frame", status="0")
                  and f"{first.get('width')}x{first.get('height')}" == size, first)
    elif display:
        mode, transfer = display.get("mode"), display.get("transfer")
        if sampled_output:
            add_check(checks, "display_transfer", (mode, transfer) in (("dce", "mec"), ("gop", "mec"), ("gop", "cpu")),
                      display)
        if mode == "gop" and transfer == "mec":
            check_output_copy(checks, "amd_gop_device_copy", output_graphics, prefix, mode, transfer, size, sampled_output)
        elif sampled_output and mode == "dce":
            check_output_copy(checks, "amd_scanout_pixels", output_graphics, prefix, mode, "mec", size, sampled=True)


def check_bound_kernel(checks, raw_serial, expected):
    records = [(i, line) for i, line in enumerate(raw_serial) if line.startswith(KERNEL_PROOF_PREFIX)]
    if not records or expected is None:
        add_check(checks, "packaged_kernel_loaded", None)
        return
    first_identity = next((i for i, line in enumerate(raw_serial)
                           if line.startswith("graphics timing: ") and IDENTITY.search(line)), len(raw_serial))
    kernel_bytes, crc32c = expected
    fields = f"bytes={kernel_bytes} crc32c={crc32c:08x}"
    add_check(checks, "packaged_kernel_loaded",
              len(records) == 1 and records[0][0] < first_identity
              and records[0][1] == KERNEL_PROOF_PREFIX + fields,
              {"expected": fields, "observed": [line for _, line in records]})


def verify(profile, build_id, serial_text, graphics_text, evidence_version=2, kernel_proof=None):
    raw_serial = [line.rstrip() for line in serial_text.splitlines()]
    serial = [SERIAL_PREFIX.sub("", line) for line in raw_serial]
    graphics = [line.rstrip() for line in graphics_text.splitlines()]
    checks = {}
    report = {"profile": profile, "expected_module_build_id": build_id, "checks": checks}
    serial_ids, graphics_ids = boot_identity(serial), boot_identity(graphics)
    paired = len(serial_ids) == 1 and serial_ids == graphics_ids
    add_check(checks, "logs_from_same_boot",
              paired if serial_ids and graphics_ids else None, {
                  "serial": sorted(serial_ids), "graphics": sorted(graphics_ids),
              })
    if paired:
        boot_id, observed = next(iter(serial_ids))
        report.update(boot_id=boot_id, module_build_id=observed)
        add_check(checks, "packaged_module_loaded", build_id == observed, observed)
    if evidence_version >= 13:
        check_bound_kernel(checks, raw_serial, kernel_proof)

    policy = last_message(serial, "gpu desktop: backend policy=")
    add_check(checks, "requested_profile", None if policy is None else
              same_values(policy, policy=profile, source="config"), policy)

    cases = messages(serial, "GFXPERF case=gpu ")
    add_check(checks, "g_result_present", True if cases else None)
    if cases:
        index, summary = cases[-1]
        verify_run(checks, profile, summary, serial, graphics, index, evidence_version)
        report["gfxperf"] = summary
    results = {check["status"] for check in checks.values()}
    report["status"] = ("REJECTED" if "fail" in results else
                        "INCOMPLETE" if "missing" in results else "PASS_NATIVE_LOG_EVIDENCE")
    return report


def check_live_draws(checks, session, paint_data, details, graphics, evidence_version):
    reports = messages(details, "GFXPERF LIVE client_pixels=")
    pixels = reports[0][1] if len(reports) == 1 else None
    expands = evidence_version >= 5
    tests_text = evidence_version >= 6
    tests_crossing = evidence_version >= 11
    pixel_proof = {"client_pixels": "99840", "mismatches": "0"}
    if expands:
        pixel_proof["cpu_outside_writes"] = "6"
    ink = numbers(pixels or {}, ("text_ink_pixels",)) if tests_text else None
    add_check(checks, "live_window_pixels", None if pixels is None else
              same_values(pixels, **pixel_proof) and
              (not tests_text or (ink is not None and 0 < ink["text_ink_pixels"] <= 128 * 36)), pixels)

    rows = [fields for _, fields in messages(graphics, "GFXPERF LIVE_DRAW ") if fields.get("session") == session]
    metrics = ("pid", "type", "ops", "device", "seed", "seed_copies", "seed_pixels", "canvas_pixels",
               "width", "height", "reused")
    first_blend = evidence_version >= 4
    if first_blend:
        metrics += ("cpu_seed",)
    if tests_text:
        metrics += ("mode",)
    if tests_crossing:
        metrics += ("cpu_seed_pixels",)
    draws = [numbers({"reused": "0", **fields}, metrics) for fields in rows]
    total_draws = 6 + int(expands) + int(tests_text) + int(tests_crossing)
    if len(draws) < total_draws or paint_data is None:
        add_check(checks, "gpu_live_draws", None, rows)
        return

    exact = len(draws) == total_draws and all(draw for draw in draws)
    if exact:
        initial_pixels = draws[0]["canvas_pixels"]
        width, height = draws[0]["width"], draws[0]["height"]
        if evidence_version >= 3:
            # The region that starts the surface is smaller than the client.
            exact = (width, height) == (312 if expands else 392, 208)
            overwrite_width, overwrite_height = 340, 160
        else:
            exact = width >= 416 and height >= 240
            overwrite_width, overwrite_height = 392, 208
        exact &= initial_pixels == width * height
        full = 392 * 208 if expands else initial_pixels
        first = (3, 1, width, height, 1, 1, initial_pixels) if first_blend else (1, 1, width, height, 0, 0, 0)
        expected = [(*first, initial_pixels)]
        if expands:
            expected.append((1, 1, 80, 208, 1, 1, initial_pixels, full))
        expected.extend((
            (1, 1, overwrite_width, overwrite_height, 1, 4, full - overwrite_width * overwrite_height, full),
            (1, 4, 8, 8, 1, 1, full, full),
            (2, 1, 12, 8, 1, 1, full, full),
            (3, 1, 16, 8, 1, 1, full, full),
            (2, 1, 2, 1, 1, 1, full, full),
        ))
        if tests_text:
            glyph = draws[-2 if tests_crossing else -1]
            text_width, text_height = glyph["width"], glyph["height"]
            exact &= glyph["mode"] == 0 and 0 < text_width <= 128 and 0 < text_height <= 36
            text_operations = 2 if evidence_version >= 12 else 1
            expected.append((3, text_operations, text_width, text_height, 1, 1, full, full))
        if tests_crossing:
            crossing = draws[-1]
            wider = 404 * 208
            exact &= crossing["mode"] == 2 and crossing["reused"] == 0
            expected.append((3, 1, 16, 16, 1, 2, wider, wider))
        keys = (
            "type", "ops", "width", "height", "seed", "seed_copies", "seed_pixels", "canvas_pixels",
        )
        for index, (draw, wanted) in enumerate(zip(draws, expected)):
            reused = draw["reused"]
            if reused not in (0, 1) or (reused and index < (3 if expands else 2)):
                exact = False
                break
            if reused:
                previous = expected[index - 1]
                wanted = (*wanted[:5], 1, previous[2] * previous[3], wanted[-1])
            cpu_seed_pixels = initial_pixels if index == 0 else 12 * 208 if tests_crossing and index == total_draws - 1 else 0
            if first_blend:
                exact &= draw["cpu_seed"] == int(cpu_seed_pixels != 0)
            if tests_crossing:
                exact &= draw["cpu_seed_pixels"] == cpu_seed_pixels
            exact &= (
                tuple(draw[key] for key in keys) == wanted and draw["pid"] == paint_data["pid"]
                and draw["device"] == draw["ops"] + draw["seed_copies"]
            )
    add_check(checks, "gpu_live_draws", exact, rows)


def check_full_paint_initialization(checks, session, paint_data, graphics):
    rows = [fields for _, fields in messages(graphics, "GFXPERF PAINT_INIT ") if fields.get("session") == session]
    metrics = ("pid", "width", "height", "copied", "skipped", "submissions", "device")
    if not rows or paint_data is None:
        add_check(checks, "gpu_full_paint_initialization", None, rows)
        return
    values = numbers(rows[0], metrics) if len(rows) == 1 else None
    exact = False
    if values:
        width, height = values["width"], values["height"]
        client_pixels = (width - 24) * (height - 47)
        exact = (width >= 440 and height >= 287 and values["skipped"] == client_pixels
                 and values["copied"] == width * height - client_pixels and values["submissions"] >= 2
                 and 140 <= values["device"] <= paint_data["device"] and values["pid"] == paint_data["pid"])
    add_check(checks, "gpu_full_paint_initialization", exact, rows)
    if exact:
        return f"{width}x{height}", width * height
    return None


def check_partial_paint_seed_copy(checks, session, paint_data, graphics, layout, sparse=False):
    rows = [fields for _, fields in messages(graphics, "GFXPERF PAINT_PARTIAL ") if fields.get("session") == session]
    if len(rows) < 2 or paint_data is None or layout is None:
        add_check(checks, "gpu_partial_paint_seed_copy", None, rows)
        return
    exact = False
    token = None
    if len(rows) == 2:
        first, second = rows
        canvas, pixels = layout
        pid = str(paint_data["pid"])
        damage = "344x68" if sparse else "16x12"
        exact = (same_values(first, pid=pid, canvas=canvas, damage="96x64", seed_pixels=str(pixels), reused="0")
                 and same_values(second, pid=pid, canvas=canvas, damage=damage)
                 and (same_values(second, reused="1", seed_pixels=str(96 * 64))
                      or same_values(second, reused="0", seed_pixels=str(pixels))))
        if sparse:
            tagged = numbers(second, ("token",))
            exact = exact and bool(tagged and tagged["token"] > 0 and second["token"] != first.get("token"))
            if exact:
                token = second["token"]
    add_check(checks, "gpu_partial_paint_seed_copy", exact, rows)
    return token


def check_sparse_paint_output(checks, session, paint_data, graphics, token, stop):
    name = "gpu_sparse_paint_output"
    if paint_data is None or token is None or stop is None:
        add_check(checks, name, None)
        return
    match = {"session": session, "token": token}
    published = [(i, fields) for i, fields in messages(graphics, "GFXPERF PAINT_REGIONS ")
                 if same_values(fields, **match)]
    presented = [(i, fields) for i, fields in messages(graphics, "GFXPERF PAINT_OUTPUT ")
                 if same_values(fields, **match)]
    evidence = {"published": [fields for _, fields in published], "presented": [fields for _, fields in presented]}
    if len(published) > 1 or len(presented) > 1:
        add_check(checks, name, False, evidence)
        return
    if not published or not presented:
        add_check(checks, name, None, evidence)
        return

    published_index, writes = published[0]
    presented_index, output = presented[0]
    # The third G Paint writes 20x11 and 16x12 pixels in separate regions.
    pixels = 20 * 11 + 16 * 12
    wrote = numbers(writes, ("pid", "rects", "pixels", "device"))
    values = numbers(output, (
        "requests", "rects", "pixels", "ready", "direct", "batches", "gpu", "cpu", "presents", "fallback", "ok",
    ))
    if not (published_index < presented_index < stop and wrote and values
            and wrote["pid"] == paint_data["pid"] and wrote["rects"] == 2 and wrote["pixels"] == pixels
            and 3 <= wrote["device"] <= paint_data["device"]):
        add_check(checks, name, False, evidence)
        return
    healthy = (values["ok"] == 1 and values["fallback"] == 0 and values["gpu"] > 0 and values["cpu"] == 0)
    exact = values["rects"] == 2 and values["pixels"] == pixels
    if healthy and not exact and values["requests"] > 1:
        # Other queued damage can join this paint. That run cannot measure
        # the isolated two-region render and must not be accepted as one.
        add_check(checks, name, None, evidence)
        return
    add_check(checks, name, healthy and exact and values["requests"] > 0 and values["ready"] == 2
              and values["direct"] == 2 and values["batches"] == 1 and values["presents"] == 1
              and values["gpu"] >= 4, evidence)


def check_first_partial_paint(checks, session, paint_data, details, graphics, stop):
    pixels = [fields for _, fields in messages(details, "GFXPERF COLD_PAINT token=")]
    sample = numbers(pixels[0], ("token", "client_pixels", "mismatches")) if len(pixels) == 1 else None
    add_check(checks, "cold_paint_pixels", None if not pixels else bool(
        sample and sample["token"] > 0 and sample["client_pixels"] == 99840 and sample["mismatches"] == 0
    ), pixels)

    name = "gpu_cold_paint_output"
    if not sample or paint_data is None or stop is None:
        add_check(checks, name, None)
        return
    match = {"session": session, "token": pixels[0]["token"]}
    published = [(i, fields) for i, fields in messages(graphics, "GFXPERF PAINT_CROP ") if same_values(fields, **match)]
    presented = [(i, fields) for i, fields in messages(graphics, "GFXPERF PAINT_OUTPUT ") if same_values(fields, **match)]
    evidence = {"published": [fields for _, fields in published], "presented": [fields for _, fields in presented]}
    if len(published) > 1 or len(presented) > 1:
        add_check(checks, name, False, evidence)
        return
    if not published or not presented:
        add_check(checks, name, None, evidence)
        return
    published_index, crop = published[0]
    presented_index, output = presented[0]
    values = numbers(output, ("requests", "rects", "pixels", "ready", "direct", "batches", "gpu", "cpu",
                              "presents", "fallback", "ok"))
    if not (published_index < presented_index < stop and values and same_values(
        crop, pid=str(paint_data["pid"]), damage="16,24,176,88", seed_pixels="0", fills="1", blits="1",
        composites="1", submissions="1", device="3"
    )):
        add_check(checks, name, False, evidence)
        return
    healthy = (values["ok"] == 1 and values["fallback"] == 0 and values["gpu"] > 0 and values["cpu"] == 0
               and values["batches"] > 0 and values["presents"] > 0)
    exact = values["rects"] == 1 and values["pixels"] == 176 * 88
    if healthy and not exact and values["requests"] > 1:
        # A different queued update merged with the crop before capture.
        add_check(checks, name, None, evidence)
        return
    add_check(checks, name, healthy and exact and values["requests"] > 0
              and values["ready"] == values["direct"] == values["presents"] == 1, evidence)


def verify_run(checks, profile, summary, serial, graphics, index, evidence_version):
    session, pci, size = (summary.get(key, "") for key in ("session", "pci", "size"))
    commands = numbers(summary, ("device", "cpu", "session"))
    caps = numbers(summary, ("caps",), 16)
    supported = bool(re.fullmatch(r"[0-9a-f]{4}:[0-9a-f]{4}", pci)) and pci.startswith(VENDORS[profile])
    add_check(checks, "renderer_matches_profile", supported and (profile != "vega10" or pci in VEGA10_DISPLAY_IDS), pci)
    add_check(checks, "native_drawing_capabilities", None if caps is None else (caps["caps"] & 7) == 7,
              summary.get("caps"))

    end = next((i for i in range(index + 1, len(serial)) if serial[i].startswith(
        ("GFXPERF END:", "GFXPERF case="))), len(serial))
    complete = end < len(serial) and serial[end].startswith("GFXPERF END:")
    add_check(checks, "completed_g_report", complete and summary.get("status") == "DONE", summary.get("status"))
    details = serial[index + 1:end]
    rows = messages(details, "GFXPERF GPU step=")
    pixels = rows[0][1] if len(rows) == 1 else None
    add_check(checks, "window_pixels", None if pixels is None else same_values(
        pixels, step="complete", frames="3", moved="1", client_pixels="99840", mismatches="0"), pixels)

    paint = [i for i, fields in messages(graphics, "GFXPERF PAINT ") if fields.get("session") == session]
    paint_fields = dict(FIELD.findall(graphics[paint[0]])) if len(paint) == 1 else {}
    paint_data = numbers(paint_fields, (
        "pid", "native_batches", "seeded", "partial", "cpu_published", "fills", "blits", "composites", "device",
    ))
    add_check(checks, "gpu_window_paint", None if paint_data is None else (
        paint_data["pid"] > 0 and paint_data["native_batches"] >= 3 and paint_data["cpu_published"] == 0
        and paint_data["fills"] >= 4 and paint_data["blits"] >= 2 and paint_data["composites"] >= 2
        and paint_data["device"] >= paint_data["fills"] + paint_data["blits"] + paint_data["composites"]
    ), paint_data)
    add_check(checks, "resident_partial_repaint", None if paint_data is None else (
        paint_data["seeded"] > 0 and paint_data["partial"] > 0
    ), None if paint_data is None else {key: paint_data[key] for key in ("seeded", "partial")})
    if evidence_version >= 2:
        check_live_draws(checks, session, paint_data, details, graphics, evidence_version)
    stop = paint[0] if len(paint) == 1 else None
    if evidence_version >= 7:
        paint_layout = check_full_paint_initialization(checks, session, paint_data, graphics)
        if evidence_version >= 8:
            token = check_partial_paint_seed_copy(checks, session, paint_data, graphics, paint_layout,
                                                 sparse=evidence_version >= 9)
            if evidence_version >= 9:
                check_sparse_paint_output(checks, session, paint_data, graphics, token, stop)
    if evidence_version >= 14:
        check_first_partial_paint(checks, session, paint_data, details, graphics, stop)

    fences = [tuple(map(int, match.groups())) for line in details if (match := RENDER_FENCE.fullmatch(line))]
    add_check(checks, "gpu_desktop_composition", None if not commands or len(fences) != 1 else
              commands["device"] > 0 and fences[0][0] > 0 and fences[0][1] == 0,
              {"device_commands": summary.get("device"), "render_fence_samples_failures_unfinished": fences})

    observed = numbers(paint_fields, ("composed_presents",))
    add_check(checks, "presented_composed_frame", None if observed is None else
              observed["composed_presents"] > 0, observed)
    visible = [i for i, fields in messages(serial[:index], "gpu desktop: native composed frame visible ")
               if f"{fields.get('width')}x{fields.get('height')}" == size]
    recovery = [i for i, line in enumerate(serial[:end]) if line.startswith("gpu desktop: CPU display recovery ")]
    add_check(checks, "native_output_active", None if not visible else not recovery or visible[-1] > recovery[-1])
    check_backend(checks, profile, pci, size, serial[:index], graphics[:stop], evidence_version)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path, help="Trusted XJ380 USB update ZIP")
    parser.add_argument("profile", choices=VENDORS)
    parser.add_argument("log_directory", type=Path, help="Directory containing both current FAT logs")
    args = parser.parse_args()
    try:
        build_id, package_files, evidence_version, kernel_proof = read_bundle(args.package, args.profile)
        files = [args.log_directory / f"{log}-current.log" for log in ("serial", "graphics")]
        data = [path.read_bytes() for path in files]
        report = verify(args.profile, build_id, *(log.decode("utf-8-sig", errors="replace") for log in data),
                        evidence_version=evidence_version, kernel_proof=kernel_proof)
        report["native_log_evidence_version"] = evidence_version
        report["package_files"] = package_files
        report["log_sha256"] = {path.name: digest(content) for path, content in zip(files, data)}
    except (ValueError, TypeError, KeyError, OSError, zipfile.BadZipFile) as error:
        parser.exit(2, f"Cannot read acceptance inputs. {error}\n")
    print(json.dumps(report, indent=2))
    return {"PASS_NATIVE_LOG_EVIDENCE": 0, "REJECTED": 1, "INCOMPLETE": 2}[report["status"]]


if __name__ == "__main__":
    raise SystemExit(main())
