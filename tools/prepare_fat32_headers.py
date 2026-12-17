#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Prepare the eight case-colliding Linux UAPI header pairs for a FAT32 root.

Only the disposable target staging tree is edited. Original package files and
their notices are retained verbatim beside a mapping; no kernel dependency is
introduced. On FAT32 both spellings resolve to a header exposing both APIs.
"""
import argparse
from pathlib import Path
import re


PAIRS = (
    ("netfilter_ipv4", "ipt_ttl.h", "ipt_TTL.h"),
    ("netfilter_ipv6", "ip6t_hl.h", "ip6t_HL.h"),
    ("netfilter", "xt_mark.h", "xt_MARK.h"),
    ("netfilter", "xt_connmark.h", "xt_CONNMARK.h"),
    ("netfilter", "xt_rateest.h", "xt_RATEEST.h"),
    ("netfilter", "xt_dscp.h", "xt_DSCP.h"),
    ("netfilter", "xt_tcpmss.h", "xt_TCPMSS.h"),
    ("netfilter_ipv4", "ipt_ecn.h", "ipt_ECN.h"),
)


def prepare(root: Path) -> int:
    include = root / "usr/include/linux"
    archive = root / "usr/share/xj380/fat32-uapi-originals"
    prepared = []
    for folder, match, target in PAIRS:
        lower, upper = include / folder / match, include / folder / target
        if not lower.exists() or not upper.exists():
            continue
        if lower.is_symlink() or upper.is_symlink() or not lower.is_file() or not upper.is_file():
            raise ValueError(f"expected regular UAPI headers: {lower}, {upper}")
        left, right = lower.read_bytes(), upper.read_bytes()
        # These are existing packaged Linux userspace API headers. Keep their
        # exact per-file exception/notices; never put them in the kernel build.
        if b"Linux-syscall-note" not in left or b"Linux-syscall-note" not in right:
            raise ValueError(f"unexpected UAPI provenance: {lower}, {upper}")
        guards = [re.search(rb"^#ifndef\s+([A-Za-z0-9_]+)\s*$", data, re.M) for data in (left, right)]
        if not all(guards):
            raise ValueError(f"missing UAPI include guards: {lower}, {upper}")
        if guards[0][1] == guards[1][1]:
            # The TTL/HL pairs originally share a guard. Give the target half
            # a distinct local guard so both sets of public types are emitted.
            guard = guards[1][1]
            right = re.sub(rb"\b" + re.escape(guard) + rb"\b", b"XJ380_FAT32_TARGET" + guard, right)
        prepared.append((folder, match, target, left, upper.read_bytes(), right))
    # Check every pair before modifying even this disposable staging tree.
    for folder, match, target, left, original_right, right in prepared:
        destination = archive / folder
        destination.mkdir(parents=True, exist_ok=True)
        (destination / (Path(match).stem + ".match.h")).write_bytes(left)
        (destination / (Path(match).stem + ".target.h")).write_bytes(original_right)
        combined = (b"/* Generated FAT32 UAPI compatibility profile: both case aliases expose both APIs.\n"
                    b" * Original headers and notices: /usr/share/xj380/fat32-uapi-originals. */\n"
                    b"#pragma once\n" + left + b"\n" + right)
        (include / folder / match).write_bytes(combined)
        (include / folder / target).unlink()
    if prepared:
        (archive / "README.txt").write_text(
            "FAT32 cannot distinguish these case-only Linux UAPI header names.\n"
            "Each pair resolves to one compatibility header containing the match and target APIs,\n"
            "in that include order. The unmodified originals and their notices are retained here.\n"
            "Use ext4 when distinct case-sensitive header/include semantics are required.\n\n" +
            "\n".join(f"linux/{folder}/{match} + linux/{folder}/{target}" for folder, match, target, *_ in prepared) + "\n")
    return len(prepared)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    args = parser.parse_args()
    print(f"FAT32 UAPI compatibility: {prepare(args.root)} case-only header pairs")
