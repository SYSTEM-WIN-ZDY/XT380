#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Match the locked Minecraft 1.20.4 button sound in QEMU's stereo HDA WAV."""
import argparse
import array
import ctypes
import hashlib
import json
import math
from pathlib import Path
import sys
import wave

CLICK_SHA1 = "ec4f4d122ab7c5d44e48419de0e3de1b0922514d"
CORRELATION_LIMIT = 0.97
STEREO_CORRELATION_LIMIT = 0.70
BLOCK = 128
PEAK_LIMIT = 96


class SoundInfo(ctypes.Structure):
    _fields_ = [
        ("frames", ctypes.c_int64), ("rate", ctypes.c_int), ("channels", ctypes.c_int),
        ("format", ctypes.c_int), ("sections", ctypes.c_int), ("seekable", ctypes.c_int),
    ]


def load_click(path):
    if hashlib.sha1(path.read_bytes()).hexdigest() != CLICK_SHA1:
        raise ValueError("Expected the official Minecraft 1.20.4 button sound")
    decoder = ctypes.CDLL("libsndfile.so.1")
    decoder.sf_open.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.POINTER(SoundInfo)]
    decoder.sf_open.restype = ctypes.c_void_p
    decoder.sf_readf_float.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_float), ctypes.c_int64]
    decoder.sf_readf_float.restype = ctypes.c_int64
    decoder.sf_close.argtypes = [ctypes.c_void_p]
    info = SoundInfo()
    stream = decoder.sf_open(bytes(path), 0x10, ctypes.byref(info))
    if not stream:
        raise ValueError("Cannot decode the locked button sound")
    try:
        if (info.rate, info.channels, info.frames) != (48000, 1, 13423):
            raise ValueError("Unexpected button sound format")
        pcm = (ctypes.c_float * info.frames)()
        if decoder.sf_readf_float(stream, pcm, info.frames) != info.frames:
            raise ValueError("The button sound is incomplete")
    finally:
        decoder.sf_close(stream)
    return pcm


def correlate(signal, template, energy):
    product = sum(x * y for x, y in zip(signal, template))
    if product <= 0:
        return 0.0
    return product / math.sqrt(energy * sum(x * x for x in signal))


def find_clicks(wav, clip, peak):
    before, after = 600, 1600
    template = clip[peak - before:peak + after]
    energy = sum(v * v for v in template)
    coarse = template[::16]
    coarse_energy = sum(v * v for v in coarse)
    frames = wav.getnframes()
    rate = wav.getframerate()
    overlap = before + after + BLOCK
    matches, max_level = [], 0
    for frame in range(0, frames, rate):
        start = max(0, frame - overlap)
        wav.setpos(start)
        requested = min(frames - start, frame - start + rate + overlap)
        data = wav.readframes(requested)
        if len(data) != requested * 4:
            raise ValueError("The WAV data is shorter than its header")
        pcm = array.array("h", data)
        if sys.byteorder != "little":
            pcm.byteswap()
        left, right = pcm[::2], pcm[1::2]
        for index in range(frame - start, min(len(left), frame - start + rate), BLOCK):
            block = left[index:index + min(BLOCK, frame - start + rate - index)]
            level = max(map(abs, block))
            max_level = max(max_level, level, max(map(abs, right[index:index + len(block)])))
            if level < PEAK_LIMIT:
                continue
            center = index + next(i for i, v in enumerate(block) if abs(v) == level)
            for lag in range(-12, 13):
                first = center - before + lag
                last = first + len(template)
                if first < 0 or last > len(left):
                    continue
                if correlate(left[first:last:16], coarse, coarse_energy) < 0.88:
                    continue
                similarity = correlate(left[first:last], template, energy)
                if similarity < CORRELATION_LIMIT:
                    continue
                # OpenAL's per-channel mix can filter and delay the right ear.
                right_similarity, delay = max(
                    (correlate(right[first + d:last + d], template, energy), d)
                    for d in range(-24, 25) if 0 <= first + d and last + d <= len(right)
                )
                if right_similarity < STEREO_CORRELATION_LIMIT:
                    continue
                sample = start + first + before - peak
                hit = {"start_frame": sample, "start_seconds": sample / rate,
                       "left_correlation": similarity, "right_correlation": right_similarity,
                       "right_match_offset_frames": delay}
                # Overlapping search windows may find the same PCM transient.
                if matches and sample - matches[-1]["start_frame"] < rate // 8:
                    if similarity > matches[-1]["left_correlation"]:
                        matches[-1] = hit
                else:
                    matches.append(hit)
    return matches, max_level


def verify(capture, asset):
    clip = load_click(asset)
    peak = max(range(len(clip)), key=lambda i: abs(clip[i]))
    with wave.open(str(capture), "rb") as wav:
        if (wav.getframerate(), wav.getnchannels(), wav.getsampwidth()) != (48000, 2, 2):
            raise ValueError("Expected QEMU HDA output at 48 kHz in stereo S16")
        matches, max_level = find_clicks(wav, clip, peak)
        frames = wav.getnframes()
    with capture.open("rb") as source:
        capture_sha256 = hashlib.file_digest(source, "sha256").hexdigest()
    return {
        "passed": len(matches) >= 2,
        "capture_sha256": capture_sha256,
        "asset_sha1": CLICK_SHA1,
        "rate": 48000,
        "channels": 2,
        "frames": frames,
        "peak": max_level,
        "minimum_left_correlation": CORRELATION_LIMIT,
        "minimum_right_correlation": STEREO_CORRELATION_LIMIT,
        "matches": matches,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("click_asset", type=Path)
    args = parser.parse_args()
    result = verify(args.capture, args.click_asset)
    print(json.dumps(result, indent=2))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
