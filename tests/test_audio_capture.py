"""The playback checker must reject silence, channel errors and wrong clocks."""
from pathlib import Path
import struct
import tempfile
import unittest
import wave
from audio_capture_check import check_capture


class CaptureTests(unittest.TestCase):
    def capture(self, mode="correct", rate=48000, frames=48000):
        with tempfile.TemporaryDirectory(prefix="xaudio-wave-") as directory:
            path = Path(directory) / "capture.wav"
            pcm = bytearray()
            for i in range(frames):
                left = 5000 if (i // 48) & 1 else -5000
                right = 5000 if (i // 24) & 1 else -5000
                if mode == "swapped":
                    left, right = right, left
                elif mode == "mono":
                    right = left
                elif mode == "silent":
                    left = right = 0
                pcm += struct.pack("<hh", left, right)
            with wave.open(str(path), "wb") as wav:
                wav.setparams((2, 2, rate, 0, "NONE", "not compressed"))
                wav.writeframes(pcm)
            return check_capture(path)

    def test_stereo_timing(self):
        result = self.capture()
        self.assertTrue(result["passed"])
        self.assertAlmostEqual(result["left_measured_hz"], 500, delta=1)
        self.assertAlmostEqual(result["right_measured_hz"], 1000, delta=1)

    def test_reject_bad_playback(self):
        for mode in ("swapped", "mono", "silent"):
            with self.subTest(mode=mode):
                self.assertFalse(self.capture(mode)["passed"])
        self.assertFalse(self.capture(rate=44100)["passed"])
        self.assertFalse(self.capture(frames=24000)["passed"])


if __name__ == "__main__":
    unittest.main()
