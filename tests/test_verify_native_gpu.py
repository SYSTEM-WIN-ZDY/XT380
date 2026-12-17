"""Check log acceptance using message layouts emitted by the desktop and GFXPERF."""

import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from verify_native_gpu import (GFXPERF, KERNEL, MODULE, ROOT_BINDING, check_backend, check_live_draws, digest,
                               read_bundle, verify)


BUILD_ID = "a" * 40
BOOT_ID = "b" * 32
IDENTITY = f"graphics timing: file=/var/log/xj380/graphics-current.log boot_id={BOOT_ID} module_build_id={BUILD_ID}\n"
PAINT = (
    "GFXPERF PAINT session=2 pid=6 native_batches=3 seeded=2 partial=2 cpu_published=0 "
    "fills=4 blits=2 composites=2 device=10 composed_presents=5\n"
)
CANVAS = 480 * 280
SPARSE_COPY = CANVAS - 392 * 208


def live_draws(canvas_width, canvas_height, overwrite_width, overwrite_height, cpu_background=False):
    surface = canvas_width * canvas_height
    first = (3, 1, 1, surface, canvas_width, canvas_height) if cpu_background else (
        1, 1, 0, 0, canvas_width, canvas_height)
    draws = (
        first,
        (1, 1, 4, surface - overwrite_width * overwrite_height, overwrite_width, overwrite_height),
        (1, 4, 1, surface, 8, 8),
        (2, 1, 1, surface, 12, 8),
        (3, 1, 1, surface, 16, 8),
        (2, 1, 1, surface, 2, 1),
    )
    return "".join(
        f"GFXPERF LIVE_DRAW session=2 pid=6 type={kind} ops={ops} device={ops + copies} "
        f"seed={int(bool(copies))} seed_copies={copies} seed_pixels={pixels} canvas_pixels={surface} "
        f"width={width} height={height}" + (f" cpu_seed={int(index == 0)}" if cpu_background else "") + "\n"
        for index, (kind, ops, copies, pixels, width, height) in enumerate(draws)
    )


LIVE_DRAWS = live_draws(480, 280, 392, 208)
CROPPED_LIVE_DRAWS = live_draws(392, 208, 340, 160)
BLENDED_LIVE_DRAWS = live_draws(392, 208, 340, 160, cpu_background=True)
EXPANDED_LIVE_DRAWS = (
    "GFXPERF LIVE_DRAW session=2 pid=6 type=3 ops=1 device=2 seed=1 seed_copies=1 seed_pixels=64896 "
    "canvas_pixels=64896 width=312 height=208 cpu_seed=1\n"
    "GFXPERF LIVE_DRAW session=2 pid=6 type=1 ops=1 device=2 seed=1 seed_copies=1 seed_pixels=64896 "
    "canvas_pixels=81536 width=80 height=208 cpu_seed=0\n"
    + "".join(BLENDED_LIVE_DRAWS.splitlines(keepends=True)[1:])
)
TEXT_LIVE_DRAWS = EXPANDED_LIVE_DRAWS.replace("\n", " mode=0\n") + (
    "GFXPERF LIVE_DRAW session=2 pid=6 type=3 ops=1 device=2 seed=1 seed_copies=1 seed_pixels=2 "
    "canvas_pixels=81536 width=11 height=16 reused=1 cpu_seed=0 mode=0\n"
)


def log_pair(profile, output):
    graphics = IDENTITY
    if profile == "intel-gen95":
        pci = "8086:5917"
        backend = (
            "gpu desktop: gen95 selected pci=0000:00:02.0 id=8086:5917\n"
            "gpu skylake: Gen9 BCS self-test status=0\n"
            "gpu skylake: Gen9 Execlists exact-pixel self-test status=0\n"
            "gpu desktop: init step=gen95-initialize status=0\n"
            "gpu desktop: init step=driver-register status=0\n"
        )
        backend += ("gpu intel gen9.5: display-register mode=gop status=0\n" if output == "gop"
                    else "gpu desktop: init step=display-register status=0\n")
    else:
        nvidia = profile == "nvidia-open"
        pci = "10de:2d59" if nvidia else "1002:687f"
        vendor = "nvidia" if nvidia else "amd"
        backend = ""
        stages = ("gsp-static-info", "copy-readback", "gr-readback") if nvidia else ("mec-readback",)
        for stage in (*stages, "driver-register"):
            backend += f"gpu {vendor}: pci=0000:01:00.0 id={pci} stage={stage} status=0 detail=0x800 file=-\n"
        prefix = "copy engine=2 runlist=5 " if nvidia else ""
        backend += f"gpu {vendor}: {prefix}completed_batches=2 verified_words={1024 if nvidia else 2048}\n"
        backend += f"gpu {vendor}: display-register mode={output} status=0\n"
        if nvidia:
            graphics += (f"gpu nvidia: first-present mode={output} width=1920 height=1080 stage=scanout-frame "
                         "status=0 detail=0x80 region=0,0,1920,1080 regions=1\n")
    report = "\n".join(
        "[xapi-serial task=gfxperf ptr=0x1234] " + message for message in (
            f"GFXPERF case=gpu status=DONE session=2 size=1920x1080 pci={pci} caps=10000000f device=50 cpu=3",
            "GFXPERF LIVE client_pixels=99840 mismatches=0",
            "GFXPERF GPU step=complete frames=3 moved=1 client_pixels=99840 mismatches=0",
            "render-fence    5    0.11     0.25     0.18       0   0/0",
            "GFXPERF END: nested wall times; histogram P95; completion is not photon latency.",
        )
    ) + "\n"
    serial = (IDENTITY + f"gpu desktop: backend policy={profile} source=config\n" + backend
              + "gpu desktop: native composed frame visible width=1920 height=1080\n" + report)
    return serial, graphics + LIVE_DRAWS + PAINT


class NativeLogTests(unittest.TestCase):
    def test_v13_binds_the_loaded_kernel_to_the_same_boot(self):
        profile = "nvidia-open"
        serial, graphics = log_pair(profile, "hybrid")
        proof = "ROOT: verified FAT32 kernel bytes=24796776 crc32c=1234abcd\n"
        result_key = "packaged_kernel_loaded"
        reported = verify(profile, BUILD_ID, proof + serial, graphics, evidence_version=12)
        self.assertNotIn(result_key, reported["checks"])
        for data, expected in (
            (proof + serial, "pass"),
            (serial, "missing"),
            (proof.replace("1234abcd", "1234abce") + serial, "fail"),
            (proof.replace("24796776", "24796775") + serial, "fail"),
            (proof + proof + serial, "fail"),
            (serial + proof, "fail"),
            ("[xapi-serial task=gfxperf ptr=0x1234] " + proof + serial, "missing"),
        ):
            with self.subTest(expected=expected, serial=data):
                result = verify(profile, BUILD_ID, data, graphics, evidence_version=13,
                                kernel_proof=(24796776, 0x1234abcd))
                self.assertEqual(result["checks"][result_key]["status"], expected)

    def test_v13_package_requires_matching_kernel_and_root_binding(self):
        profile = "nvidia-open"
        kernel = b"standalone kernel fixture"
        crc = 0x1234abcd
        binding = (struct.pack("<8sII", b"XJROOT01", 2, 96) + bytes(64)
                   + struct.pack("<QII", len(kernel), crc, 0))
        common = {MODULE: b"graphics", GFXPERF: b"gfxperf", f"configs/{profile}.conf": b"nvidia-open\n"}
        with tempfile.TemporaryDirectory() as directory:
            package = Path(directory) / "test.zip"
            for version, changes, metadata_crc, expected in (
                (12, {}, crc, None),
                (13, {KERNEL: kernel, ROOT_BINDING: binding}, crc, (len(kernel), crc)),
                (14, {KERNEL: kernel, ROOT_BINDING: binding}, crc, (len(kernel), crc)),
                (15, {KERNEL: kernel, ROOT_BINDING: binding}, crc, ValueError),
                (13, {KERNEL: kernel}, crc, KeyError),
                (13, {KERNEL: kernel, ROOT_BINDING: binding[:-1]}, crc, ValueError),
                (13, {KERNEL: kernel, ROOT_BINDING: binding}, crc + 1, ValueError),
                (13, {KERNEL: kernel + b"x", ROOT_BINDING: binding}, crc, ValueError),
                (13, {KERNEL: b"x" * len(kernel), ROOT_BINDING: binding}, crc, ValueError),
            ):
                with self.subTest(version=version, manifest_crc=metadata_crc, expected=expected):
                    files = {**common, **changes}
                    manifest = {
                        "module_build_id": BUILD_ID,
                        "profiles": [profile],
                        "native_log_evidence_version": version,
                        "files": {name: digest(data) for name, data in files.items()},
                    }
                    if version >= 13:
                        manifest["kernel_update"] = {
                            "payload": KERNEL, "sha256": digest(kernel),
                            "root_binding": {"payload": ROOT_BINDING, "sha256": digest(binding),
                                             "kernel_bytes": len(kernel), "kernel_crc32c": metadata_crc},
                        }
                    with zipfile.ZipFile(package, "w") as archive:
                        for name, data in files.items():
                            archive.writestr(name, data)
                        archive.writestr("manifest.json", json.dumps(manifest))
                    if isinstance(expected, type):
                        with self.assertRaises(expected):
                            read_bundle(package, profile)
                    else:
                        build, hashes, observed, proof = read_bundle(package, profile)
                        self.assertEqual((build, observed, proof), (BUILD_ID, version, expected))
                        self.assertEqual(hashes, manifest["files"])

    def test_gen95_restart_requires_a_new_sample_for_the_current_output(self):
        serial, graphics = log_pair("intel-gen95", "gop")
        prior = ("gpu intel gen9.5: first-present mode=gop transfer=bcs status=0 "
                 "width=1920 height=1080 regions=1 samples=128\n")
        for mode, check in (("gop", "intel_gop_device_copy"), ("scanout", "intel_scanout_pixels")):
            initial = serial + prior
            restart = f"gpu intel gen9.5: acceleration restart attempt=1 mode={mode} transfer=bcs status=0\n"
            frame = prior.replace("mode=gop", f"mode={mode}")
            for tail, expected in (("", "missing"), (frame, "pass"), (frame.replace("samples=128", "samples=0"), "fail")):
                checks = {}
                check_backend(checks, "intel-gen95", "8086:5916", "1920x1080",
                              (initial + restart + tail).splitlines(), graphics.splitlines(), 11)
                self.assertEqual(checks["display_registered"]["status"], "pass")
                self.assertEqual(checks[check]["status"], expected, checks)
            checks = {}
            failed = restart.replace("status=0", "status=-5")
            check_backend(checks, "intel-gen95", "8086:5916", "1920x1080",
                          (initial + restart + frame + failed).splitlines(), graphics.splitlines(), 11)
            self.assertEqual(checks["display_registered"]["status"], "fail")
            self.assertEqual(checks[check]["status"], "missing")

    def test_v11_requires_the_cpu_strip_and_gpu_blend_in_one_crossing_batch(self):
        older = TEXT_LIVE_DRAWS.replace("cpu_seed=1", "cpu_seed=1 cpu_seed_pixels=64896")
        older = older.replace("cpu_seed=0", "cpu_seed=0 cpu_seed_pixels=0")
        crossing = (
            "GFXPERF LIVE_DRAW session=2 pid=6 type=3 ops=1 device=3 seed=1 seed_copies=2 seed_pixels=84032 "
            "canvas_pixels=84032 width=16 height=16 reused=0 cpu_seed=1 mode=2 cpu_seed_pixels=2496\n"
        )
        pixels = ["GFXPERF LIVE client_pixels=99840 mismatches=0 cpu_outside_writes=6 text_ink_pixels=82"]
        for draw, expected in (
            (crossing, "pass"),
            ("", "missing"),
            (crossing.replace("session=2", "session=3"), "missing"),
            (crossing.replace("cpu_seed_pixels=2496", "cpu_seed_pixels=84032"), "fail"),
            (crossing.replace("cpu_seed_pixels=2496", "cpu_seed_pixels=0"), "fail"),
            (crossing.replace("device=3", "device=2"), "fail"),
            (crossing.replace("mode=2", "mode=0"), "fail"),
            (crossing.replace("reused=0", "reused=1"), "fail"),
        ):
            with self.subTest(expected=expected, draw=draw):
                checks = {}
                check_live_draws(checks, "2", {"pid": 6}, pixels, (older + draw).splitlines(), 11)
                self.assertEqual(checks["gpu_live_draws"]["status"], expected, checks)
                self.assertEqual(checks["live_window_pixels"]["status"], "pass", checks)

    def test_v12_requires_both_overlapping_glyph_composites_in_one_batch(self):
        original = TEXT_LIVE_DRAWS.strip().replace("cpu_seed=1", "cpu_seed=1 cpu_seed_pixels=64896")
        original = original.replace("cpu_seed=0", "cpu_seed=0 cpu_seed_pixels=0")
        lines = original.splitlines()
        crossing = ("GFXPERF LIVE_DRAW session=2 pid=6 type=3 ops=1 device=3 seed=1 seed_copies=2 seed_pixels=84032 "
                    "canvas_pixels=84032 width=16 height=16 reused=0 cpu_seed=1 mode=2 cpu_seed_pixels=2496")
        single = lines[-1]
        overlap = single.replace("ops=1 device=2", "ops=2 device=3")
        self.assertNotEqual(single, overlap)
        pixels = ["GFXPERF LIVE client_pixels=99840 mismatches=0 cpu_outside_writes=6 text_ink_pixels=82"]
        for version, glyph, status in (
            (11, single, "pass"),
            (12, overlap, "pass"),
            (12, single, "fail"),
            (12, overlap.replace("device=3", "device=2"), "fail"),
            (12, overlap.replace("mode=0", "mode=2"), "fail"),
        ):
            with self.subTest(version=version, glyph=glyph):
                checks = {}
                check_live_draws(checks, "2", {"pid": 6}, pixels, [*lines[:-1], glyph, crossing], version)
                self.assertEqual(checks["gpu_live_draws"]["status"], status, checks)

    def test_v10_requires_sampled_output_for_gen95_and_vega_device_copies(self):
        for profile, display, mode, transfer in (
            ("intel-gen95", "direct", "scanout", "bcs"),
            ("intel-gen95", "gop", "gop", "bcs"),
            ("vega10", "dce", "dce", "mec"),
            ("vega10", "gop", "gop", "mec"),
        ):
            with self.subTest(profile=profile, mode=mode):
                serial, graphics = log_pair(profile, display)
                serial = serial.replace("LIVE client_pixels=99840 mismatches=0",
                                        "LIVE client_pixels=99840 mismatches=0 cpu_outside_writes=6 text_ink_pixels=82")
                serial = serial.replace(f"mode={display} status=0\n", f"mode={display} status=0 transfer={transfer}\n")
                graphics = graphics.replace(LIVE_DRAWS, TEXT_LIVE_DRAWS).removesuffix(PAINT) + (
                    "GFXPERF PAINT_INIT session=2 pid=6 width=504 height=327 copied=30408 skipped=134400 "
                    "submissions=2 device=144\n"
                    "GFXPERF PAINT_PARTIAL session=2 pid=6 canvas=504x327 damage=96x64 "
                    "seed_pixels=164808 reused=0 token=51\n"
                    "GFXPERF PAINT_PARTIAL session=2 pid=6 canvas=504x327 damage=344x68 "
                    "seed_pixels=6144 reused=1 token=52\n"
                    "GFXPERF PAINT_REGIONS session=2 pid=6 token=52 rects=2 pixels=412 device=3\n"
                    "GFXPERF PAINT_OUTPUT session=2 token=52 requests=1 rects=2 pixels=412 "
                    "ready=2 direct=2 batches=1 gpu=4 cpu=0 presents=1 fallback=0 ok=1\n"
                ) + PAINT.replace("device=10 composed", "device=157 composed")
                label = "intel gen9.5" if profile == "intel-gen95" else "amd"
                proof = (f"gpu {label}: first-present mode={mode} transfer={transfer} status=0 "
                         "width=1920 height=1080 regions=1 samples=128\n")
                for record, expected in (
                    (proof, "PASS_NATIVE_LOG_EVIDENCE"),
                    ("", "INCOMPLETE"),
                    (proof.replace(" samples=128", ""), "REJECTED"),
                    (proof.replace("samples=128", "samples=0"), "REJECTED"),
                    (proof.replace("samples=128", "samples=129"), "REJECTED"),
                    (proof.replace("status=0", "status=-5"), "REJECTED"),
                    (proof.replace("height=1080", "height=720"), "REJECTED"),
                ):
                    if profile == "intel-gen95":
                        result = verify(profile, BUILD_ID, serial.replace("gpu desktop: native composed",
                                                                         record + "gpu desktop: native composed"),
                                        graphics, evidence_version=10)
                    else:
                        result = verify(profile, BUILD_ID, serial, IDENTITY + record + graphics.removeprefix(IDENTITY),
                                        evidence_version=10)
                    self.assertEqual(result["status"], expected, result)

    def test_vega_restart_requires_samples_after_matching_restart(self):
        for mode, field in (("dce", "amd_scanout_pixels"), ("gop", "amd_gop_device_copy")):
            serial, _ = log_pair("vega10", mode)
            serial = serial.replace(f"display-register mode={mode} status=0",
                                    f"display-register mode={mode} status=0 transfer=mec")
            restart = f"gpu amd: acceleration restart attempt=1 mode={mode} transfer=mec status=0\n"
            pixels = (f"gpu amd: first-present mode={mode} transfer=mec status=0 "
                      "width=1920 height=1080 regions=1 samples=128\n")
            for telemetry, state in ((restart + pixels, "pass"), (pixels + restart, "missing"),
                                     (pixels, "missing"),
                                     (restart + pixels.replace("samples=128", "samples=0"), "fail")):
                with self.subTest(mode=mode, state=state):
                    checks = {}
                    check_backend(checks, "vega10", "1002:687f", "1920x1080",
                                  (serial + restart).splitlines(), telemetry.splitlines(), 11)
                    self.assertEqual(checks["display_registered"]["status"], "pass")
                    self.assertEqual(checks[field]["status"], state)
            checks = {}
            later = restart.replace("attempt=1", "attempt=2").replace("status=0", "status=-5")
            check_backend(checks, "vega10", "1002:687f", "1920x1080",
                          (serial + restart + later).splitlines(), (restart + pixels).splitlines(), 11)
            self.assertEqual(checks["display_registered"]["status"], "fail")

    def test_gop_device_copy_requires_retired_copy_for_this_mode(self):
        for profile, label, transfer in (("vega10", "amd", "mec"), ("intel-gen95", "intel gen9.5", "bcs")):
            serial, graphics = log_pair(profile, "gop")
            gpu_serial = serial.replace("mode=gop status=0", f"mode=gop status=0 transfer={transfer}")
            retired = (f"gpu {label}: first-present mode=gop transfer={transfer} status=0 "
                       "width=1920 height=1080\n")
            for proof, status in ((retired, "PASS_NATIVE_LOG_EVIDENCE"), ("", "INCOMPLETE"),
                                  (retired.replace("width=1920", "width=800"), "REJECTED"),
                                  (retired.replace("status=0", "status=-1"), "REJECTED")):
                with self.subTest(profile=profile, proof=proof):
                    report = verify(profile, BUILD_ID, gpu_serial, graphics.replace(PAINT, proof + PAINT))
                    self.assertEqual(report["status"], status, report)

    def test_nvidia_requires_first_present_after_the_current_display_registration(self):
        profile = "nvidia-open"
        serial, graphics = log_pair(profile, "hybrid")
        original = "gpu nvidia: display-register mode=hybrid status=0"
        initial = original + " attempt=0\n"
        restart = "gpu nvidia: display-register mode=console status=0 attempt=1\n"
        later = restart.replace("attempt=1", "attempt=2")
        serial = serial.replace(original + "\n", initial + restart)
        first = next(line for line in graphics.splitlines(keepends=True)
                     if line.startswith("gpu nvidia: first-present "))
        graphics = graphics.replace(first, initial + first)
        for after_first, expected in (
            (restart + first, "PASS_NATIVE_LOG_EVIDENCE"),
            (restart, "INCOMPLETE"),
            ("", "INCOMPLETE"),
            (later + first, "INCOMPLETE"),
            (restart + first + later, "INCOMPLETE"),
            (restart + first.replace("status=0", "status=-5"), "REJECTED"),
        ):
            with self.subTest(after_first=after_first):
                report = verify(profile, BUILD_ID, serial, graphics.replace(PAINT, after_first + PAINT))
                self.assertEqual(report["status"], expected, report)

    def test_complete_backend_evidence_and_output_paths(self):
        for profile, output in (("nvidia-open", "console"), ("nvidia-open", "hybrid"),
                                ("intel-gen95", "direct"), ("intel-gen95", "gop"),
                                ("vega10", "dce"), ("vega10", "gop")):
            with self.subTest(profile=profile, output=output):
                report = verify(profile, BUILD_ID, *log_pair(profile, output))
                self.assertEqual(report["status"], "PASS_NATIVE_LOG_EVIDENCE", report)

    def test_v3_requires_first_partial_fill_preserving_the_cpu_background(self):
        for profile, output in (("nvidia-open", "hybrid"), ("intel-gen95", "gop"), ("vega10", "dce")):
            with self.subTest(profile=profile):
                serial, graphics = log_pair(profile, output)
                cropped = graphics.replace(LIVE_DRAWS, CROPPED_LIVE_DRAWS)
                report = verify(profile, BUILD_ID, serial, cropped, evidence_version=3)
                self.assertEqual(report["status"], "PASS_NATIVE_LOG_EVIDENCE", report)
                whole_window = verify(profile, BUILD_ID, serial, graphics, evidence_version=3)
                self.assertEqual(whole_window["checks"]["gpu_live_draws"]["status"], "fail")
                wrong_outside_pixel = serial.replace("LIVE client_pixels=99840 mismatches=0",
                                                     "LIVE client_pixels=99840 mismatches=1")
                corrupted = verify(profile, BUILD_ID, wrong_outside_pixel, cropped, evidence_version=3)
                self.assertEqual(corrupted["status"], "REJECTED")

    def test_v4_requires_one_cpu_background_and_two_first_device_commands(self):
        for profile, output in (("nvidia-open", "hybrid"), ("intel-gen95", "gop"), ("vega10", "dce")):
            with self.subTest(profile=profile):
                serial, graphics = log_pair(profile, output)
                blended = graphics.replace(LIVE_DRAWS, BLENDED_LIVE_DRAWS)
                accepted = verify(profile, BUILD_ID, serial, blended, evidence_version=4)
                self.assertEqual(accepted["status"], "PASS_NATIVE_LOG_EVIDENCE", accepted)
                for wrong in (blended.replace("cpu_seed=1", "cpu_seed=0"),
                              blended.replace("cpu_seed=0", "cpu_seed=1"),
                              blended.replace("type=3 ops=1 device=2", "type=3 ops=1 device=1", 1),
                              graphics.replace(LIVE_DRAWS, CROPPED_LIVE_DRAWS)):
                    report = verify(profile, BUILD_ID, serial, wrong, evidence_version=4)
                    self.assertEqual(report["checks"]["gpu_live_draws"]["status"], "fail")

    def test_v5_requires_resident_expansion_and_outside_writes(self):
        for profile, output in (("nvidia-open", "hybrid"), ("intel-gen95", "gop"), ("vega10", "dce")):
            with self.subTest(profile=profile):
                serial, graphics = log_pair(profile, output)
                report = serial.replace("LIVE client_pixels=99840 mismatches=0",
                                        "LIVE client_pixels=99840 mismatches=0 cpu_outside_writes=6")
                grown = graphics.replace(LIVE_DRAWS, EXPANDED_LIVE_DRAWS)
                accepted = verify(profile, BUILD_ID, report, grown, evidence_version=5)
                self.assertEqual(accepted["status"], "PASS_NATIVE_LOG_EVIDENCE", accepted)
                missing_writes = verify(profile, BUILD_ID, serial, grown, evidence_version=5)
                self.assertEqual(missing_writes["checks"]["live_window_pixels"]["status"], "fail")
                wrong_size = grown.replace("canvas_pixels=81536 width=80", "canvas_pixels=64896 width=80")
                wrong_copy = grown.replace("seed_pixels=64896 canvas_pixels=81536 width=80",
                                          "seed_pixels=81536 canvas_pixels=81536 width=80")
                for log in (wrong_size, wrong_copy):
                    rejected = verify(profile, BUILD_ID, report, log, evidence_version=5)
                    self.assertEqual(rejected["checks"]["gpu_live_draws"]["status"], "fail")
                missing = verify(profile, BUILD_ID, report, graphics.replace(LIVE_DRAWS, BLENDED_LIVE_DRAWS),
                                 evidence_version=5)
                self.assertEqual(missing["status"], "INCOMPLETE")

    def test_v6_requires_source_over_text_on_the_retained_canvas(self):
        for profile, output in (("nvidia-open", "hybrid"), ("intel-gen95", "gop"), ("vega10", "dce")):
            with self.subTest(profile=profile):
                serial, graphics = log_pair(profile, output)
                report = serial.replace("LIVE client_pixels=99840 mismatches=0",
                                        "LIVE client_pixels=99840 mismatches=0 cpu_outside_writes=6 text_ink_pixels=82")
                text_draws = graphics.replace(LIVE_DRAWS, TEXT_LIVE_DRAWS)
                accepted = verify(profile, BUILD_ID, report, text_draws, evidence_version=6)
                self.assertEqual(accepted["status"], "PASS_NATIVE_LOG_EVIDENCE", accepted)
                for broken in (text_draws.replace("reused=1 cpu_seed=0 mode=0", "reused=1 cpu_seed=0 mode=2"),
                               text_draws.replace("width=11 height=16", "width=11 height=37"),
                               text_draws.replace("seed_pixels=2 canvas_pixels=81536",
                                                  "seed_pixels=176 canvas_pixels=81536")):
                    rejected = verify(profile, BUILD_ID, report, broken, evidence_version=6)
                    self.assertEqual(rejected["checks"]["gpu_live_draws"]["status"], "fail")
                for ink in ("", " text_ink_pixels=0", " text_ink_pixels=9999"):
                    invalid = verify(profile, BUILD_ID, report.replace(" text_ink_pixels=82", ink), text_draws,
                                     evidence_version=6)
                    self.assertEqual(invalid["checks"]["live_window_pixels"]["status"], "fail")

    def test_cpu_pixel_match_does_not_pass(self):
        profile = "nvidia-open"
        serial, graphics = log_pair(profile, "hybrid")
        serial = serial.replace("pci=10de:2d59 caps=10000000f device=50", "pci=1234:1111 caps=0 device=0")
        graphics = graphics.replace(PAINT, PAINT.replace("cpu_published=0", "cpu_published=3")
                                    .replace("composed_presents=5", "composed_presents=0"))
        graphics = graphics.replace(LIVE_DRAWS, "")
        report = verify(profile, BUILD_ID, serial, graphics)
        self.assertEqual(report["status"], "REJECTED")
        self.assertEqual(report["checks"]["window_pixels"]["status"], "pass")
        self.assertEqual(report["checks"]["live_window_pixels"]["status"], "pass")
        self.assertEqual(report["checks"]["gpu_live_draws"]["status"], "missing")
        for check in ("renderer_matches_profile", "gpu_window_paint", "gpu_desktop_composition",
                      "presented_composed_frame"):
            self.assertEqual(report["checks"][check]["status"], "fail")

    def test_v7_requires_full_client_overwrite_and_two_gpu_submissions(self):
        profile = "nvidia-open"
        serial, graphics = log_pair(profile, "hybrid")
        serial = serial.replace("LIVE client_pixels=99840 mismatches=0",
                                "LIVE client_pixels=99840 mismatches=0 cpu_outside_writes=6 text_ink_pixels=82")
        graphics = graphics.replace(LIVE_DRAWS, TEXT_LIVE_DRAWS).replace("device=10 composed", "device=157 composed")
        line = ("GFXPERF PAINT_INIT session=2 pid=6 width=504 height=327 copied=30408 skipped=134400 "
                "submissions=2 device=144\n")
        report = verify(profile, BUILD_ID, serial, graphics + line, evidence_version=7)
        self.assertEqual(report["status"], "PASS_NATIVE_LOG_EVIDENCE", report)
        missing = verify(profile, BUILD_ID, serial, graphics, evidence_version=7)
        self.assertEqual(missing["status"], "INCOMPLETE")
        for invalid in (line.replace("skipped=134400", "skipped=164808"),
                        line.replace("copied=30408", "copied=164808"),
                        line.replace("submissions=2", "submissions=1"),
                        line.replace("device=144", "device=0"),
                        line.replace("pid=6", "pid=7"), line + line):
            rejected = verify(profile, BUILD_ID, serial, graphics + invalid, evidence_version=7)
            self.assertEqual(rejected["checks"]["gpu_full_paint_initialization"]["status"], "fail")

    def test_v8_requires_the_prior_damage_size_for_partial_reuse(self):
        for profile, output in (("nvidia-open", "hybrid"), ("intel-gen95", "gop"), ("vega10", "dce")):
            with self.subTest(profile=profile):
                serial, graphics = log_pair(profile, output)
                serial = serial.replace("LIVE client_pixels=99840 mismatches=0",
                                        "LIVE client_pixels=99840 mismatches=0 cpu_outside_writes=6 text_ink_pixels=82")
                graphics = graphics.replace(LIVE_DRAWS, TEXT_LIVE_DRAWS).replace("device=10 composed", "device=157 composed")
                graphics += ("GFXPERF PAINT_INIT session=2 pid=6 width=504 height=327 copied=30408 skipped=134400 "
                             "submissions=2 device=144\n")
                first = ("GFXPERF PAINT_PARTIAL session=2 pid=6 canvas=504x327 damage=96x64 "
                         "seed_pixels=164808 reused=0\n")
                reused = ("GFXPERF PAINT_PARTIAL session=2 pid=6 canvas=504x327 damage=16x12 "
                          "seed_pixels=6144 reused=1\n")
                fallback = reused.replace("seed_pixels=6144 reused=1", "seed_pixels=164808 reused=0")
                for second in (reused, fallback):
                    report = verify(profile, BUILD_ID, serial, graphics + first + second, evidence_version=8)
                    self.assertEqual(report["status"], "PASS_NATIVE_LOG_EVIDENCE", report)
                missing = verify(profile, BUILD_ID, serial, graphics + first, evidence_version=8)
                self.assertEqual(missing["status"], "INCOMPLETE")
                for wrong in (reused.replace("seed_pixels=6144", "seed_pixels=192"),
                              reused.replace("seed_pixels=6144", "seed_pixels=164808"),
                              reused.replace("pid=6", "pid=8"),
                              reused.replace("canvas=504x327", "canvas=504x326"),
                              fallback.replace("seed_pixels=164808", "seed_pixels=6144"), reused + reused):
                    report = verify(profile, BUILD_ID, serial, graphics + first + wrong, evidence_version=8)
                    self.assertEqual(report["checks"]["gpu_partial_paint_seed_copy"]["status"], "fail")

    def test_v9_tracks_the_same_sparse_paint_through_render_and_present(self):
        init = ("GFXPERF PAINT_INIT session=2 pid=6 width=504 height=327 copied=30408 skipped=134400 "
                "submissions=2 device=144\n")
        partial = (
            "GFXPERF PAINT_PARTIAL session=2 pid=6 canvas=504x327 damage=96x64 seed_pixels=164808 reused=0 token=51\n"
            "GFXPERF PAINT_PARTIAL session=2 pid=6 canvas=504x327 damage=344x68 seed_pixels=6144 reused=1 token=52\n"
        )
        issued = "GFXPERF PAINT_REGIONS session=2 pid=6 token=52 rects=2 pixels=412 device=3\n"
        completed = (
            "GFXPERF PAINT_OUTPUT session=2 token=52 requests=1 rects=2 pixels=412 "
            "ready=2 direct=2 batches=1 gpu=4 cpu=0 presents=1 fallback=0 ok=1\n"
        )
        final = PAINT.replace("device=10 composed", "device=157 composed")
        for profile, mode in (("nvidia-open", "hybrid"), ("intel-gen95", "gop"), ("vega10", "dce")):
            with self.subTest(profile=profile):
                serial, graphics = log_pair(profile, mode)
                serial = serial.replace("LIVE client_pixels=99840 mismatches=0",
                                        "LIVE client_pixels=99840 mismatches=0 cpu_outside_writes=6 text_ink_pixels=82")
                prefix = graphics.replace(LIVE_DRAWS, TEXT_LIVE_DRAWS).removesuffix(PAINT) + init + partial + issued
                report = verify(profile, BUILD_ID, serial, prefix + completed + final, evidence_version=9)
                self.assertEqual(report["status"], "PASS_NATIVE_LOG_EVIDENCE", report)
                for missing in ("", completed.replace("token=52", "token=51"),
                                completed.replace("session=2", "session=1"),
                                completed.replace("requests=1 rects=2 pixels=412", "requests=2 rects=3 pixels=768")):
                    report = verify(profile, BUILD_ID, serial, prefix + missing + final, evidence_version=9)
                    self.assertEqual(report["status"], "INCOMPLETE", report)
                for rejected in (
                    completed.replace("batches=1", "batches=2") + final,
                    completed.replace("pixels=412", "pixels=23392") + final,
                    completed.replace("presents=1", "presents=2") + final,
                    completed.replace("cpu=0", "cpu=1") + final,
                    completed.replace("direct=2", "direct=0") + final,
                    completed.replace("ok=1", "ok=0") + final,
                    completed + completed + final,
                    final + completed,
                ):
                    report = verify(profile, BUILD_ID, serial, prefix + rejected, evidence_version=9)
                    self.assertEqual(report["status"], "REJECTED", report)

    def test_v14_binds_the_first_cropped_paint_to_pixel_check_and_display(self):
        pixel_check = "GFXPERF COLD_PAINT token=50 client_pixels=99840 mismatches=0"
        crop = ("GFXPERF PAINT_CROP session=2 pid=6 token=50 damage=16,24,176,88 seed_pixels=0 "
                "fills=1 blits=1 composites=1 submissions=1 device=3\n")
        output = ("GFXPERF PAINT_OUTPUT session=2 token=50 requests=1 rects=1 pixels=15488 "
                  "ready=1 direct=1 batches=1 gpu=2 cpu=0 presents=1 fallback=0 ok=1\n")
        for profile, mode in (("nvidia-open", "hybrid"), ("intel-gen95", "gop"), ("vega10", "dce")):
            serial, graphics = log_pair(profile, mode)
            serial = serial.replace("GFXPERF LIVE client_pixels=", pixel_check
                                    + "\n[xapi-serial task=gfxperf ptr=0x1234] GFXPERF LIVE client_pixels=")
            older = verify(profile, BUILD_ID, serial, graphics, evidence_version=13)
            self.assertNotIn("cold_paint_pixels", older["checks"])
            self.assertNotIn("gpu_cold_paint_output", older["checks"])
            for details, expected in (
                (crop + output + PAINT, "pass"),
                (crop + PAINT, "missing"),
                (crop.replace("token=50", "token=51") + output + PAINT, "missing"),
                (crop + output.replace("session=2", "session=1") + PAINT, "missing"),
                (crop + output.replace("requests=1 rects=1 pixels=15488", "requests=2 rects=2 pixels=17000")
                 + PAINT, "missing"),
                (crop.replace("pid=6", "pid=7") + output + PAINT, "fail"),
                (crop.replace("damage=16,24,176,88", "damage=16,24,480,280") + output + PAINT, "fail"),
                (crop.replace("seed_pixels=0", "seed_pixels=15488") + output + PAINT, "fail"),
                (crop.replace("device=3", "device=2") + output + PAINT, "fail"),
                (crop + output.replace("cpu=0", "cpu=1") + PAINT, "fail"),
                (crop + output.replace("fallback=0 ok=1", "fallback=1 ok=0") + PAINT, "fail"),
                (crop + output + output + PAINT, "fail"),
                (output + crop + PAINT, "fail"),
                (crop + PAINT + output, "fail"),
            ):
                with self.subTest(profile=profile, expected=expected, details=details):
                    result = verify(profile, BUILD_ID, serial, graphics.replace(PAINT, details), evidence_version=14)
                    self.assertEqual(result["checks"]["cold_paint_pixels"]["status"], "pass")
                    self.assertEqual(result["checks"]["gpu_cold_paint_output"]["status"], expected)
            for observed, expected in ((pixel_check.replace("mismatches=0", "mismatches=4"), "fail"),
                                       (pixel_check.replace("client_pixels=99840", "client_pixels=15488"), "fail"),
                                       ("unrelated result", "missing")):
                result = verify(profile, BUILD_ID, serial.replace(pixel_check, observed),
                                graphics.replace(PAINT, crop + output + PAINT), evidence_version=14)
                self.assertEqual(result["checks"]["cold_paint_pixels"]["status"], expected)

    def test_live_draws_must_match_the_same_session_pid_and_sparse_copy(self):
        profile = "nvidia-open"
        serial, graphics = log_pair(profile, "hybrid")
        without_live = graphics.replace(LIVE_DRAWS, "")
        missing = verify(profile, BUILD_ID, serial, without_live)
        self.assertEqual(missing["checks"]["gpu_live_draws"]["status"], "missing")
        self.assertEqual(missing["status"], "INCOMPLETE")
        older_serial = "".join(line for line in serial.splitlines(keepends=True)
                               if "GFXPERF LIVE client_pixels=" not in line)
        older = verify(profile, BUILD_ID, older_serial, without_live, evidence_version=1)
        self.assertEqual(older["status"], "PASS_NATIVE_LOG_EVIDENCE")
        stale_draws = graphics.replace(LIVE_DRAWS, LIVE_DRAWS.replace("session=2", "session=1"))
        stale = verify(profile, BUILD_ID, serial, stale_draws)
        self.assertEqual(stale["status"], "INCOMPLETE")
        for replacement in (LIVE_DRAWS.replace("pid=6", "pid=7"),
                            LIVE_DRAWS.replace(f"seed_pixels={SPARSE_COPY}", f"seed_pixels={CANVAS}")):
            wrong = verify(profile, BUILD_ID, serial, graphics.replace(LIVE_DRAWS, replacement))
            self.assertEqual(wrong["checks"]["gpu_live_draws"]["status"], "fail")
            self.assertEqual(wrong["status"], "REJECTED")

    def test_retired_live_surface_must_copy_the_previous_damage(self):
        profile = "nvidia-open"
        serial, graphics = log_pair(profile, "hybrid")
        draws = LIVE_DRAWS.splitlines(keepends=True)
        previous_damage = 8 * 8
        draws[3] = draws[3].replace(f"seed_pixels={CANVAS}", f"seed_pixels={previous_damage}").rstrip() + " reused=1\n"
        recycled = graphics.replace(LIVE_DRAWS, "".join(draws))
        self.assertEqual(verify(profile, BUILD_ID, serial, recycled)["status"], "PASS_NATIVE_LOG_EVIDENCE")
        incorrect = recycled.replace(f"seed_pixels={previous_damage} ", "seed_pixels=63 ")
        self.assertEqual(verify(profile, BUILD_ID, serial, incorrect)["checks"]["gpu_live_draws"]["status"], "fail")

    def test_boot_and_module_must_match(self):
        profile = "intel-gen95"
        serial, graphics = log_pair(profile, "gop")
        wrong_boot = verify(profile, BUILD_ID, serial, graphics.replace(BOOT_ID, "c" * 32))
        wrong_module = verify(profile, "d" * 40, serial, graphics)
        self.assertEqual(wrong_boot["checks"]["logs_from_same_boot"]["status"], "fail")
        self.assertEqual(wrong_module["checks"]["packaged_module_loaded"]["status"], "fail")
        self.assertEqual(wrong_boot["status"], "REJECTED")
        self.assertEqual(wrong_module["status"], "REJECTED")

    def test_newest_g_run_cannot_borrow_the_older_paint_or_present(self):
        profile = "nvidia-open"
        serial, graphics = log_pair(profile, "console")
        duplicate = verify(profile, BUILD_ID, serial, graphics + PAINT)
        self.assertEqual(duplicate["checks"]["gpu_window_paint"]["status"], "missing")
        self.assertEqual(duplicate["status"], "INCOMPLETE")
        old_run = verify(profile, BUILD_ID, serial, graphics.replace(" composed_presents=5", ""))
        self.assertEqual(old_run["checks"]["presented_composed_frame"]["status"], "missing")
        self.assertEqual(old_run["status"], "INCOMPLETE")
        newer = serial + serial[serial.index("[xapi-serial"):].replace("session=2", "session=3")
        result = verify(profile, BUILD_ID, newer, graphics)
        self.assertEqual(result["gfxperf"]["session"], "3")
        self.assertEqual(result["status"], "INCOMPLETE")

    def test_backend_phase_must_match_rendering_device(self):
        profile = "vega10"
        serial, graphics = log_pair(profile, "dce")
        bad_phase = serial.replace("pci=0000:01:00.0 id=1002:687f stage=mec-readback",
                                   "pci=0000:02:00.0 id=1002:687f stage=mec-readback")
        result = verify(profile, BUILD_ID, bad_phase, graphics)
        self.assertEqual(result["checks"]["mec-readback"]["status"], "missing")
        self.assertEqual(result["status"], "INCOMPLETE")

    def test_vega10_workstation_evidence_matches_the_probed_asic(self):
        profile = "vega10"
        serial, graphics = log_pair(profile, "dce")
        for device in ("6861", "6863", "6868", "687f"):
            with self.subTest(device=device):
                pci = "1002:" + device
                captured = serial.replace("1002:687f", pci)
                result = verify(profile, BUILD_ID, captured, graphics)
                self.assertEqual(result["checks"]["renderer_matches_profile"]["status"], "pass")
                self.assertEqual(result["checks"]["mec-readback"]["status"], "pass")
                mismatched = captured.replace(f"id={pci} stage=mec-readback", "id=1002:686c stage=mec-readback")
                result = verify(profile, BUILD_ID, mismatched, graphics)
                self.assertEqual(result["checks"]["mec-readback"]["status"], "missing")
        for device in ("686c", "66af", "15dd"):
            with self.subTest(device=device):
                captured = serial.replace("1002:687f", "1002:" + device)
                result = verify(profile, BUILD_ID, captured, graphics)
                self.assertEqual(result["checks"]["renderer_matches_profile"]["status"], "fail")
                self.assertEqual(result["status"], "REJECTED")

    def test_cpu_display_recovery_during_the_run_blocks_pass(self):
        profile = "intel-gen95"
        serial, graphics = log_pair(profile, "direct")
        first = serial.index("[xapi-serial")
        serial = serial[:first] + "gpu desktop: CPU display recovery status=0\n" + serial[first:]
        result = verify(profile, BUILD_ID, serial, graphics)
        self.assertEqual(result["checks"]["native_output_active"]["status"], "fail")
        self.assertEqual(result["status"], "REJECTED")


if __name__ == "__main__":
    unittest.main()
