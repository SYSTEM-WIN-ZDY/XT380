"""Measure silent SDL2 audio callbacks independently of QEMU and the guest OS.

Run long enough to detect a host backend that degrades after initial playback:
    python3 tests/probe_sdl_audio.py --seconds 300 --samples 512
SDL_AUDIODRIVER and PulseAudio environment settings retain their normal effect.
"""
import argparse
import ctypes
import ctypes.util
import json
import math
from pathlib import Path
import sys
import time


AudioCallback = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int)


class AudioSpec(ctypes.Structure):
    _fields_ = [
        ("freq", ctypes.c_int), ("format", ctypes.c_uint16),
        ("channels", ctypes.c_uint8), ("silence", ctypes.c_uint8),
        ("samples", ctypes.c_uint16), ("padding", ctypes.c_uint16),
        ("size", ctypes.c_uint32), ("callback", AudioCallback), ("userdata", ctypes.c_void_p),
    ]


def load_sdl():
    candidates = [ctypes.util.find_library("SDL2"), ctypes.util.find_library("SDL2-2.0"),
                  "libSDL2-2.0.so.0", "libSDL2.so", "SDL2.dll", "libSDL2.dylib"]
    for candidate in dict.fromkeys(candidates):
        if not candidate:
            continue
        try:
            return ctypes.CDLL(candidate)
        except OSError:
            pass
    raise RuntimeError("SDL2 shared library was not found; install the host SDL2 runtime to run this probe")


def probe(seconds, samples, result):
    sdl = load_sdl()
    sdl.SDL_Init.argtypes, sdl.SDL_Init.restype = [ctypes.c_uint32], ctypes.c_int
    sdl.SDL_GetError.argtypes, sdl.SDL_GetError.restype = [], ctypes.c_char_p
    sdl.SDL_GetCurrentAudioDriver.argtypes, sdl.SDL_GetCurrentAudioDriver.restype = [], ctypes.c_char_p
    sdl.SDL_OpenAudioDevice.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.POINTER(AudioSpec),
                                      ctypes.POINTER(AudioSpec), ctypes.c_int]
    sdl.SDL_OpenAudioDevice.restype = ctypes.c_uint32
    sdl.SDL_PauseAudioDevice.argtypes, sdl.SDL_PauseAudioDevice.restype = [ctypes.c_uint32, ctypes.c_int], None
    sdl.SDL_CloseAudioDevice.argtypes, sdl.SDL_CloseAudioDevice.restype = [ctypes.c_uint32], None
    sdl.SDL_Quit.argtypes, sdl.SDL_Quit.restype = [], None
    state = {"tracking": False, "callbacks": 0, "last": None, "max_gap": 0.0}

    @AudioCallback
    def callback(context, buffer, length):
        # SDL requests signed 16-bit PCM, whose silence is all zero bytes.
        ctypes.memset(buffer, 0, length)
        if state["tracking"]:
            now = time.monotonic()
            if state["last"] is not None:
                state["max_gap"] = max(state["max_gap"], now - state["last"])
            state["last"] = now
            state["callbacks"] += 1

    def maximum_gap(now):
        idle = 0.0 if state["last"] is None else now - state["last"]
        return max(state["max_gap"], idle)

    def error(operation):
        detail = sdl.SDL_GetError()
        return RuntimeError(operation + ": " + (detail.decode(errors="replace") if detail else "unknown SDL error"))

    device = 0
    try:
        if sdl.SDL_Init(0x10) != 0:  # SDL_INIT_AUDIO
            raise error("SDL audio initialization failed")
        driver = sdl.SDL_GetCurrentAudioDriver()
        result["driver"] = driver.decode(errors="replace") if driver else None
        requested = AudioSpec(freq=44100, format=0x8010, channels=2, samples=samples, callback=callback)
        obtained = AudioSpec()
        device = sdl.SDL_OpenAudioDevice(None, 0, ctypes.byref(requested), ctypes.byref(obtained), 0)
        if not device:
            raise error("SDL playback device could not be opened")
        if not obtained.samples or not obtained.freq:
            raise RuntimeError("SDL returned an invalid callback size or playback frequency")
        result.update(obtained_samples=obtained.samples, frequency=obtained.freq)
        print(f"SDL driver={result['driver']} frequency={obtained.freq} samples={obtained.samples}", flush=True)
        # Initialization and device-open delays are outside the measurement.
        # A first callback establishes the gap baseline; later silence still
        # contributes through the final idle interval.
        started = time.monotonic()
        state["tracking"] = True
        sdl.SDL_PauseAudioDevice(device, 0)
        next_report = started + 5
        while True:
            now = time.monotonic()
            if now >= started + seconds:
                break
            time.sleep(max(0.0, min(next_report, started + seconds) - now))
            now = time.monotonic()
            if now >= next_report:
                print(json.dumps({"seconds": round(now - started, 3), "callbacks": state["callbacks"],
                                  "max_gap_seconds": round(maximum_gap(now), 6)}), flush=True)
                next_report = now + 5
        finished = time.monotonic()
        state["tracking"] = False
        elapsed = finished - started
        gap = maximum_gap(finished)
        rate_ratio = state["callbacks"] * obtained.samples / (elapsed * obtained.freq)
        result.update(seconds=round(elapsed, 6), callbacks=state["callbacks"], max_gap_seconds=round(gap, 6),
                      rate_ratio=round(rate_ratio, 6),
                      healthy=state["callbacks"] > 0 and gap <= 1.0 and rate_ratio >= 0.9)
    finally:
        state["tracking"] = False
        if device:
            sdl.SDL_CloseAudioDevice(device)
        sdl.SDL_Quit()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=float, default=300)
    parser.add_argument("--samples", type=int, default=512)
    parser.add_argument("--output", type=Path, help="Write the final diagnostic result as JSON")
    args = parser.parse_args()
    if not math.isfinite(args.seconds) or args.seconds <= 0:
        parser.error("--seconds must be a finite positive number")
    if not 1 <= args.samples <= 65535:
        parser.error("--samples must be between 1 and 65535")
    result = {"driver": None, "obtained_samples": 0, "frequency": 0, "seconds": 0.0, "callbacks": 0,
              "max_gap_seconds": 0.0, "rate_ratio": 0.0, "healthy": False}
    try:
        probe(args.seconds, args.samples, result)
    except (OSError, RuntimeError) as error:
        result["error"] = str(error)
        print("SDL audio probe: " + str(error), file=sys.stderr)
    encoded = json.dumps(result, indent=2) + "\n"
    print(encoded, end="", flush=True)
    if args.output:
        try:
            args.output.write_text(encoded, encoding="utf-8")
        except OSError as error:
            print("Cannot write SDL audio probe result: " + str(error), file=sys.stderr)
            return 1
    return 0 if result["healthy"] else 1


if __name__ == "__main__":
    sys.exit(main())
