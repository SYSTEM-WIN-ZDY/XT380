#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Boot an exact production ISO against saturated-PMBR NVMe fixtures.

Only owned /tmp images are seeded. The guest scans partitions without applying
an installation or tool job. Both a compatible GPT and a corrupted backup are
checked through the real native GUI/service, with exact log evidence and a
byte-for-byte unchanged target image after host-requested VM shutdown.
"""
import argparse
from pathlib import Path
import re
import struct
import time
from types import SimpleNamespace

import run_installer_native_qemu as native
from run_installer_partitions_qemu import seed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-iso", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--timeout", type=int, default=180)
    args = parser.parse_args()
    work = native.owned_work(args.work)
    assert not (work / "results.json").exists(), "use a fresh work directory"
    index = native.imported("pmbr_vm_index", native.ROOT / "tools/make_installer_stream_index.py")
    crc = index.CRC()
    native.encoder.crc32c = crc.digest
    results = []
    try:
        for label, damaged in (("saturated", False), ("backup-crc", True)):
            directory = native.owned_work(work / label)
            settings = SimpleNamespace(
                root_pak=native.ROOT / "out/installer-root.pak",
                system_pak=native.ROOT / "out/system-payload.pak",
                kernel=native.ROOT / "out/kernel.krl", efi=native.ROOT / "out/BOOTX64.efi",
                boot_root=native.ROOT / "out/installer-boot", bios=native.ROOT / "OVMF.fd",
                filesystem="ext4", target_mib=512, memory_mib=2048, cpu="max", virtio_rng=True,
                keyboard=True, esp_mib=0, source_iso=args.source_iso.resolve(), buses=["nvme"],
            )
            plan = native.prepare(settings, directory)
            case = directory / "nvme"
            target = case / "data.img"
            seed(target, same_disk=True)
            with target.open("r+b") as stream:
                stream.seek(458)
                stream.write(struct.pack("<I", 0xffffffff))
                if damaged:
                    stream.seek(target.stat().st_size - 512 + 16)
                    value = stream.read(1)
                    stream.seek(-1, 1)
                    stream.write(bytes([value[0] ^ 1]))
            initial = native.sha(target)
            plan["partition_fixture"] = True
            plan["cases"][0]["target_initially_zero"] = False
            plan["cases"][0]["target_initial_sha256"] = initial
            native.save(directory / "plan.json", plan)
            native.launch(directory, plan, "nvme")
            try:
                native.wait_ready(case, args.timeout)

                def scanned():
                    content = native.serial(case)
                    if damaged:
                        return re.search(r"partition reject .*reason=backup-header-crc error=-22", content)
                    return re.search(r"partition layout handle=\d+ scheme=3 rows=(\d+) result=0", content)

                match = native.wait_for(case, scanned, args.timeout, label + " partition scan")
                content = native.serial(case)
                if damaged:
                    assert re.search(r"partition field lba=1048575 slot=0 actual=0x[0-9a-f]+ expected=0x[0-9a-f]+",
                                     content), "missing precise backup-CRC field evidence"
                    assert re.search(r"partition layout handle=\d+ scheme=0 rows=0 result=-22", content)
                    assert "pmbr-size=0xffffffff" not in content, "failed GPT must not be logged as accepted"
                else:
                    assert int(match[1]) >= 3
                    assert "pmbr-size=0xffffffff disk-last-lba=1048575 GPT-verified" in content
                    assert "installer: partition reject" not in content
                time.sleep(2)
                screen = native.screenshot(case, label + "-partitions")
                evidence = [line for line in content.splitlines() if "installer: partition" in line]
                result = {"case": label, "pass": True, "bus": "nvme", "log": evidence, "screen": screen,
                          "guest_actions": "partition scan only; no installation or formatting"}
            finally:
                if not (case / "vm-result.json").exists():
                    native.save(case / "stop-requested.json", {"host_stop_after_read_only_scan": True})
                    native.monitor(case, "quit")
                    native.wait_for(case, lambda: (case / "vm-result.json").exists(), 45, "owned VM exit")
            assert native.sha(target) == initial, "partition scan changed the target disk"
            native.unchanged(plan)
            result["target_bytes_unchanged"] = True
            results.append(result)
            native.save(work / "results.json", {"cases": results})
            print(label, "PASS", flush=True)
    finally:
        crc.close()
    print("Production ISO NVMe scan evidence:", work / "results.json", flush=True)


if __name__ == "__main__":
    main()
