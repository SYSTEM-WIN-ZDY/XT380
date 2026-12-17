"""Verify the NVIDIA GSP 570.190 inputs and optionally stage them in a system root."""

import argparse
import hashlib
from pathlib import Path
import tempfile


FIRMWARE = {
    "ga102-gsp-570.190.bin": (64108272, "eb92d12eef04eafac12e31f50ebef097aa236cb389ac651496f8f12e38d1aadd"),
    "gb202-bootloader-570.190.bin": (200812, "e5e505fb453bcd618a4966464aa601e97a1ced2b1d450cab5bcb69e4043dc7f2"),
    "gb202-fmc-570.190.bin": (199820, "e0950cdd16fe7045adbce11543f5b6d13146fca89e78158a9ab07d28dcbe576a"),
    "ad102-bootloader-570.190.bin": (36972, "65ab2e6b6e0fca95365c4deac79a34582abcfeb15b6ae234138f22e7183118a8"),
    "ad102-booter-load-570.190.bin": (57720, "8b293e19b637c5e22c87a2428d1c71bb13e0904e8a88ac6b3c6c1f2679c6e37a"),
    "ga102-bootloader-570.190.bin": (24684, "82428f532240727e95bb3083fbaaba9b2cc7b937314323f2d546ce7245f27fad"),
    "ga102-booter-load-570.190.bin": (61304, "4497e3eff7e95c774b8a569d17b27c08c9650158d10b229d2be81cdcad9a085b"),
    "tu102-gsp-570.190.bin": (28910680, "fa7c5344bff5e2addc6fa2bb095cbe7e483f607e5f1f11b255c49a72f7f4317e"),
    "tu102-bootloader-570.190.bin": (4196, "12e987b636c2f00fa40f42fd95097515c0817b158119c584049a37faf38f8f96"),
    "tu102-booter-load-570.190.bin": (59272, "7bb181f544a942299bbf4642da6d9bb58bfed8459725094e2ace56647cd3ec8c"),
    "tu116-booter-load-570.190.bin": (59016, "9bd01804b4b91d92904e7735b025e07a3c935bc6fb92e3833e85c297546025b9"),
    "tu102-sec2-loader-570.190.bin": (768, "f21f1cfbb8fffa8067685314367fc4c50f3f84dd99eda7c19db4292d9269b9d9"),
}

FAMILIES = {
    "blackwell": ("ga102-gsp-570.190.bin", "gb202-bootloader-570.190.bin", "gb202-fmc-570.190.bin"),
    "ada": ("ga102-gsp-570.190.bin", "ad102-bootloader-570.190.bin", "ad102-booter-load-570.190.bin"),
    "ampere": ("ga102-gsp-570.190.bin", "ga102-bootloader-570.190.bin", "ga102-booter-load-570.190.bin"),
    "turing": ("tu102-gsp-570.190.bin", "tu102-bootloader-570.190.bin", "tu102-booter-load-570.190.bin",
               "tu116-booter-load-570.190.bin", "tu102-sec2-loader-570.190.bin"),
}
FAMILIES["all"] = tuple(dict.fromkeys(name for names in FAMILIES.values() for name in names))


def verify(path, output=None):
    expected_size, expected_hash = FIRMWARE[path.name]
    digest = hashlib.sha256()
    remaining = expected_size
    with path.open("rb") as source:
        while remaining:
            block = source.read(min(1 << 20, remaining))
            if not block:
                raise ValueError(f"{path} is shorter than {expected_size} bytes")
            digest.update(block)
            if output is not None:
                output.write(block)
            remaining -= len(block)
        if source.read(1):
            raise ValueError(f"{path} is larger than {expected_size} bytes")
    if digest.hexdigest() != expected_hash:
        raise ValueError(f"{path} has an unexpected SHA-256 digest")


def prepare(firmware_dir, *, family, system_root=None):
    if family not in FAMILIES:
        raise ValueError(f"unknown NVIDIA firmware family {family!r}, choose {', '.join(FAMILIES)}")
    names = FAMILIES[family]
    if system_root is None:
        for name in names:
            verify(firmware_dir / name)
    else:
        if not system_root.is_dir():
            raise ValueError(f"system root does not exist: {system_root}")
        destination = system_root / "system/firmware/nvidia"
        destination.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".gsp-", dir=destination) as temporary:
            staging = Path(temporary)
            for name in names:
                with (staging / name).open("xb") as output:
                    verify(firmware_dir / name, output)
            for name in names:
                (staging / name).replace(destination / name)
    for name in names:
        print(f"570.190 verified {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware_dir", type=Path)
    parser.add_argument("--family", choices=FAMILIES, default="blackwell")
    parser.add_argument("--system-root", type=Path, help="Stage verified files under this existing root")
    args = parser.parse_args()
    try:
        prepare(args.firmware_dir, family=args.family, system_root=args.system_root)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
