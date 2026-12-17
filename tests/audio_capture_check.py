"""Check the runtime probe's one-second 500Hz-left / 1000Hz-right PCM signal."""
import array
import math
import wave


def tone_power(samples, frequency, rate):
    coefficient = 2 * math.cos(2 * math.pi * frequency / rate)
    a = b = 0.0
    for value in samples:
        c = value + coefficient * a - b
        b, a = a, c
    return max(0.0, a * a + b * b - coefficient * a * b)


def crossing_rate(samples, rate):
    crossings = []
    negative = False
    for i, value in enumerate(samples):
        if value < -200:
            negative = True
        elif value > 200 and negative:
            crossings.append(i)
            negative = False
    if len(crossings) < 3:
        return 0.0
    return (len(crossings) - 1) * rate / (crossings[-1] - crossings[0])


def check_capture(path):
    with wave.open(str(path), "rb") as wav:
        if wav.getnchannels() != 2 or wav.getsampwidth() != 2:
            raise ValueError("Expected stereo S16 capture")
        rate = wav.getframerate()
        pcm = array.array("h", wav.readframes(wav.getnframes()))
    peak = max(map(abs, pcm), default=0)
    window = rate // 20
    matches = []
    for start in range(0, len(pcm) // 2 - window, window):
        left = pcm[start * 2:(start + window) * 2:2]
        right = pcm[start * 2 + 1:(start + window) * 2:2]
        l500, l1000 = (tone_power(left, hz, rate) for hz in (500, 1000))
        r500, r1000 = (tone_power(right, hz, rate) for hz in (500, 1000))
        if (math.sqrt(l500) * 2 / window > 200 and math.sqrt(r1000) * 2 / window > 200 and
                l500 > l1000 * 16 and r1000 > r500 * 16):
            lhz, rhz = crossing_rate(left, rate), crossing_rate(right, rate)
            if abs(lhz - 500) < 5 and abs(rhz - 1000) < 10:
                matches.append((start, lhz, rhz))
    duration = len(matches) * window / rate
    # Allow a boundary window at each end; underruns/incorrect pitch shorten
    # the matching signal rather than being hidden by a nonzero peak test.
    return {"passed": peak > 64 and .8 <= duration <= 1.15, "peak": peak,
            "channel_tone_seconds": round(duration, 3), "rate": rate,
            "left_hz": 500, "right_hz": 1000,
            "left_measured_hz": round(sum(m[1] for m in matches) / len(matches), 2) if matches else 0,
            "right_measured_hz": round(sum(m[2] for m in matches) / len(matches), 2) if matches else 0}
