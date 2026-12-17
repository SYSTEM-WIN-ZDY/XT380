"""Run the real user-mode WAV decoder/worker against host files and partial PCM I/O."""
import math
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
import wave

ROOT = Path(__file__).resolve().parents[1]


class AudioPlayerTests(unittest.TestCase):
    def test_streaming_and_worker_lifetime(self):
        with tempfile.TemporaryDirectory(prefix="xj380-audio-player-") as directory:
            tmp = Path(directory)
            decoder = tmp / "player.o"
            subprocess.run(["g++", "-std=c++11", "-g", "-ffreestanding", "-fno-builtin", "-fno-exceptions",
                            "-nostdinc", "-I", str(ROOT / "user/xapi/include"),
                            "-fsanitize=address,undefined", "-c", str(ROOT / "user/xapi/xaudio_player.cpp"),
                            "-o", str(decoder)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            mp3 = tmp / "mp3.o"
            subprocess.run(["g++", "-std=c++11", "-g", "-ffreestanding", "-fno-builtin", "-fno-exceptions",
                            "-nostdinc", "-I", str(ROOT / "user/xapi/include"),
                            "-fsanitize=address,undefined", "-c", str(ROOT / "user/xapi/xmp3.cpp"),
                            "-o", str(mp3)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            binary = tmp / "player-test"
            subprocess.run(["g++", "-std=c++17", "-pthread", "-fsanitize=address,undefined", "-g",
                            str(ROOT / "tests/audio_player_harness.cpp"), str(decoder), str(mp3),
                            "-Wl,--wrap=usleep", "-o", str(binary)], check=True)
            good = tmp / "sound.wav"
            bad = tmp / "bad.wav"
            bad.write_bytes(b"RIFF\xff\xff\xff\xffWAVE" + bytes(20))
            mp3_file = tmp / "sound.mp3"
            from test_xmp3 import encode
            try:
                encode(mp3_file, 44100, 2)
            except OSError:
                mp3_file = None
            env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"}
            for width in (1, 2, 3, 4):
                for channels in (1, 2):
                    with self.subTest(width=width, channels=channels):
                        samples = bytearray()
                        for i in range(11025):
                            sample = int(6000 * math.sin(i * .1))
                            value = (sample // 256 + 128) if width == 1 else sample * (1 << (8 * (width - 2)))
                            samples += value.to_bytes(width, "little", signed=width != 1) * channels
                        with wave.open(str(good), "wb") as audio:
                            audio.setparams((channels, width, 44100, 0, "NONE", "not compressed"))
                            audio.writeframes(samples)
                        subprocess.run([str(binary), str(good), str(bad)], check=True, env=env)

            # Windows writers can put 24 valid bits in a 32-bit PCM container.
            pcm_guid = bytes.fromhex("0100000000001000800000aa00389b71")
            fmt = struct.pack("<HHIIHHHHI", 0xfffe, 2, 44100, 44100 * 8, 8, 32, 22, 24, 3) + pcm_guid
            chunks = b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(samples)) + samples
            good.write_bytes(b"RIFF" + struct.pack("<I", 4 + len(chunks)) + b"WAVE" + chunks)
            command = [str(binary), str(good), str(bad)]
            if mp3_file:
                command.append(str(mp3_file))
            subprocess.run(command, check=True, env=env)


if __name__ == "__main__":
    unittest.main()
