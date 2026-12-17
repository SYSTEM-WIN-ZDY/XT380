#!/usr/bin/env python3
"""Deterministic offline word/reading/frequency index. No packages or network."""
from collections import Counter, defaultdict
from pathlib import Path
import argparse
import hashlib
import json
import math
import re
import unicodedata

HERE = Path(__file__).resolve().parent


def syllable(sound):
    value = unicodedata.normalize("NFD", sound).replace("u\u0308", "v")
    value = "".join(c for c in value if not unicodedata.combining(c)).lower()
    return value if re.fullmatch("[a-z]+", value) else None


def generate(output):
    manifest = json.loads((HERE / "data/SOURCES.json").read_text())
    for name, info in manifest.items():
        digest = hashlib.sha256((HERE / "data" / name).read_bytes()).hexdigest()
        if digest != info["sha256"]:
            raise ValueError(f"Source checksum mismatch: {name}")
    frequencies = {}
    for line in (HERE / "data/frequency.txt").read_text().splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[1].isdigit():
            frequencies[fields[0]] = int(fields[1])
    readings = defaultdict(set)
    primary_readings = {}
    for line in (HERE / "data/phrases.txt").read_text().splitlines():
        if line.startswith("#") or ": " not in line:
            continue
        word, sounds = line.split(": ", 1)
        sounds = tuple(syllable(s) for s in sounds.split())
        if len(word) != len(sounds) or not all(sounds) or len(word) > 12:
            continue
        if not all("\u3400" <= c <= "\u9fff" or "\U00020000" <= c <= "\U0003134a" for c in word):
            continue
        if frequencies.get(word, 0) >= 3 or len(word) <= 2:
            readings[word].add(sounds)
    for line in (HERE / "data/pinyin.txt").read_text().splitlines():
        match = re.match(r"U\+([0-9A-F]+): ([^#]+)", line)
        if match:
            word = chr(int(match[1], 16))
            for sound in match[2].strip().split(","):
                normalized = syllable(sound)
                if normalized:
                    readings[word].add((normalized,))
                    primary_readings.setdefault(word, normalized)
    for line in (HERE / "data/platform_words.tsv").read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        word, sounds, frequency = line.split("\t")
        readings[word].add(tuple(sounds.split()))
        frequencies[word] = int(frequency)
    vocabulary = sorted(readings)
    ids = {word: i + 1 for i, word in enumerate(vocabulary)}
    rows = []
    for word in vocabulary:
        for sounds in sorted(readings[word]):
            frequency = max(1, frequencies.get(word, 1))
            if len(word) == 1 and primary_readings.get(word) != sounds[0]:
                frequency = max(1, frequency // 32)
            rows.append(("".join(sounds), "'".join(sounds), word, frequency))
    rows.sort(key=lambda r: (r[0], -r[3], r[2], r[1]))

    # Derive backed-off word transitions from longer dictionary compounds.
    # This is a compact statistical model, not a corpus of hard-coded sentences.
    pairs = Counter()
    for word, frequency in frequencies.items():
        if word not in ids or not 3 <= len(word) <= 12 or frequency < 10:
            continue
        paths = [None] * (len(word) + 1)
        paths[0] = (0.0, [])
        for start in range(len(word)):
            if paths[start] is None:
                continue
            for end in range(start + 1, len(word) + 1):
                part = word[start:end]
                if start == 0 and end == len(word) or part not in ids:
                    continue
                score = paths[start][0] + math.log2(max(1, frequencies.get(part, 1))) - 26
                if paths[end] is None or score > paths[end][0]:
                    paths[end] = (score, paths[start][1] + [part])
        if paths[-1]:
            parts = paths[-1][1]
            for left, right in zip(parts, parts[1:]):
                pairs[ids[left], ids[right]] += frequency
    followers = defaultdict(list)
    for (left, right), count in pairs.items():
        if count >= 5:
            followers[left].append((right, count))
    transitions = []
    for left, values in sorted(followers.items()):
        for right, count in sorted(values, key=lambda p: (-p[1], p[0]))[:8]:
            transitions.append((left, right, count))
    transitions.sort()

    pools = {"keys": bytearray(b"\0"), "sounds": bytearray(b"\0"), "texts": bytearray(b"\0")}
    offsets = {name: {} for name in pools}

    def add(pool, value):
        if value not in offsets[pool]:
            offsets[pool][value] = len(pools[pool])
            pools[pool].extend(value.encode() + b"\0")
        return offsets[pool][value]

    for word in vocabulary:
        add("texts", word)
    records = []
    representative = [0] * (len(vocabulary) + 1)
    for i, (key, sounds, word, frequency) in enumerate(rows):
        records.append((add("keys", key), add("sounds", sounds), add("texts", word), frequency, ids[word]))
        representative[ids[word]] = i
    lines = ["// Generated offline by generate_lexicon.py. See data/SOURCES.json and LICENSE.*.",
             "#pragma once", "#include <stdint.h>",
             "struct PinyinWord { uint32_t key, sounds, text, frequency, id; };",
             "struct PinyinPair { uint32_t left, right, frequency; };"]
    for name, pool in pools.items():
        lines.append(f"static const char lex_{name}[] =")
        # Octal escapes cannot consume the next UTF-8 byte or digit.
        for start in range(0, len(pool), 256):
            chunk = pool[start:start + 256]
            lines.append('"' + "".join(f"\\{b:03o}" for b in chunk) + '"')
        lines[-1] += ";"
    lines.append("static const PinyinWord lex_words[] = {")
    lines.extend("    {%s}," % ",".join(map(str, row)) for row in records)
    lines.append("};\nstatic const uint32_t lex_representative[] = {")
    for start in range(0, len(representative), 32):
        lines.append("    " + ",".join(map(str, representative[start:start + 32])) + ",")
    lines.append("};\nstatic const uint32_t lex_text_by_id[] = {0,")
    for start in range(0, len(vocabulary), 32):
        lines.append("    " + ",".join(str(offsets['texts'][w]) for w in vocabulary[start:start + 32]) + ",")
    lines.append("};\nstatic const PinyinPair lex_pairs[] = {")
    lines.extend("    {%d,%d,%d}," % row for row in transitions)
    lines.append("};\n")
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text("\n".join(lines))
    summary = {"words": len(vocabulary), "readings": len(rows), "transitions": len(transitions),
               "string_bytes": sum(map(len, pools.values()))}
    output.with_suffix(".stats.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(summary)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=Path, default=HERE.parents[1] / "out/inmeth_pinyin/lexicon.generated.h")
    generate(parser.parse_args().out)
