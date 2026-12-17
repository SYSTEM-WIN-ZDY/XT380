"""Read live audio counters through an existing VM's HMP monitor.

Create AudioLatencyProbe once per run, then call snapshot(vm) at each stage.
The guest keeps running: only gva2gpa and bounded physical xp reads are sent.
Counters are sampled separately, not as an atomic guest-wide transaction.
Backend is a worker-local optimized variable, so its maximum gap is explicitly
unavailable; no stack/register guesses or debugger are used.

Run this file with --self-test for offline parser/monitor fixtures.
"""
import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import struct
import subprocess
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
_ANSI = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")
# Exact demangled names and sizes, checked against nm -a -S -C. audio_ready
# consists of the eight HDA_AUDIO_PERIODS bools, not a uint64_t counter.
_SYMBOLS = {
    "render_underruns": ("(anonymous namespace)::render_underruns", 8),
    "hda_irq_count": ("audio_irq_count", 8),
    "audio_poll_time_ns": ("audio_poll_time", 8),
    "audio_progress_time_ns": ("audio_progress_time", 8),
    "audio_sequence": ("audio_sequence", 8),
    "audio_position": ("audio_position", 4),
    "audio_ready": ("audio_ready", 8),
}


@dataclass(frozen=True)
class Symbol:
    address: int
    size: int


def _plain(value):
    if isinstance(value, bytes):
        value = value.decode("utf-8", errors="replace")
    return _ANSI.sub("", str(value)).replace("\r", "")


def _diagnostic(value):
    # Monitor echoes can be thousands of terminal-control characters. Keep
    # errors useful and bounded, and never propagate a full memory/serial dump.
    return " ".join(_plain(value).split())[-240:]


def parse_symbols(output):
    wanted = {name: (key, size) for key, (name, size) in _SYMBOLS.items()}
    result = {}
    for line in output.splitlines():
        match = re.fullmatch(r"\s*([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+([A-Za-z])\s+(.+?)\s*", line)
        if not match or match[4] not in wanted:
            continue
        key, expected = wanted[match[4]]
        address, size = int(match[1], 16), int(match[2], 16)
        if key in result:
            raise ValueError("ambiguous ELF symbol: " + key)
        if size != expected or match[3] not in "bBdD":
            raise ValueError(f"unexpected ELF symbol layout: {key} size={size} type={match[3]}")
        if address < 0xffff800000000000 or address % min(size, 8):
            raise ValueError("unexpected kernel symbol address/alignment: " + key)
        result[key] = Symbol(address, size)
    missing = sorted(set(_SYMBOLS) - set(result))
    if missing:
        raise ValueError("missing ELF audio symbols: " + ", ".join(missing))
    return result


def parse_gva2gpa(output):
    matches = re.findall(r"(?m)^\s*gpa:\s*0x([0-9a-fA-F]+)\s*$", _plain(output))
    if len(matches) != 1:
        raise ValueError("gva2gpa did not return one physical address: " + _diagnostic(output))
    address = int(matches[0], 16)
    if address >= 1 << 52:
        raise ValueError("gva2gpa returned an invalid physical address")
    return address


def parse_xp(output, address, words):
    if words < 1 or words > 32:
        raise ValueError("physical read must contain 1..32 uint64 words")
    values = {}
    for line in _plain(output).splitlines():
        match = re.fullmatch(r"\s*(?:0x)?([0-9a-fA-F]+):\s*((?:0x[0-9a-fA-F]{16}\s*)+)\s*", line)
        if not match:
            continue
        start = int(match[1], 16)
        for offset, word in enumerate(re.findall(r"0x([0-9a-fA-F]{16})", match[2])):
            current = start + offset * 8
            if not address <= current < address + words * 8 or current % 8:
                raise ValueError("xp returned an unexpected address")
            if current in values:
                raise ValueError("xp returned duplicate data")
            values[current] = int(word, 16)
    if len(values) != words:
        raise ValueError("xp returned incomplete data: " + _diagnostic(output))
    return b"".join(struct.pack("<Q", values[address + offset * 8]) for offset in range(words))


class AudioLatencyProbe:
    def __init__(self, kernel=None, *, nm="nm", _nm_output=None):
        self.kernel = Path(kernel or ROOT / "out/kernel.krl")
        self.symbols = {}
        self._groups = []
        self._physical_pages = {}
        self._vm_key = None
        self._errors = []
        try:
            if _nm_output is None:
                output = subprocess.run([nm, "-a", "-S", "-C", str(self.kernel)],
                                        capture_output=True, text=True, check=True, timeout=15).stdout
                metadata = self.kernel.stat()
                self._elf_identity = (metadata.st_size, metadata.st_mtime_ns)
            else:
                output = _nm_output
                self._elf_identity = None
            self.symbols = parse_symbols(output)
            # Coalesce nearby symbols within one permanent kernel page. Each
            # physical read stays <=256 bytes; normal snapshots need two xp's.
            for key, symbol in sorted(self.symbols.items(), key=lambda item: item[1].address):
                start = symbol.address & ~7
                end = (symbol.address + symbol.size + 7) & ~7
                if (self._groups and start // 4096 == self._groups[-1][0] // 4096 and
                        end - self._groups[-1][0] <= 256):
                    self._groups[-1][1] = end
                    self._groups[-1][2].append(key)
                else:
                    self._groups.append([start, end, [key]])
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            self._errors.append("audio probe initialization: " + _diagnostic(error))

    def snapshot(self, vm):
        started = time.monotonic_ns()
        result = {"host_mono_ns": started, "available": False,
                  **{key: None for key in _SYMBOLS},
                  "backend_max_service_gap_ns": None,
                  "backend_unavailable_reason": "Backend is an optimized worker-local variable"}
        diagnostics = list(self._errors)
        if not diagnostics:
            try:
                if self._elf_identity is not None:
                    metadata = self.kernel.stat()
                    if (metadata.st_size, metadata.st_mtime_ns) != self._elf_identity:
                        raise ValueError("kernel ELF changed after probe initialization")
                vm_key = (id(vm), getattr(getattr(vm, "process", None), "pid", None))
                if self._vm_key != vm_key:
                    self._physical_pages.clear()
                    self._vm_key = vm_key
                for start, end, keys in self._groups:
                    try:
                        page = start & ~4095
                        if page not in self._physical_pages:
                            physical = parse_gva2gpa(vm.monitor(f"gva2gpa 0x{page:x}"))
                            if physical % 4096:
                                raise ValueError("translated kernel page is not page-aligned")
                            self._physical_pages[page] = physical
                        physical = self._physical_pages[page] + start - page
                        words = (end - start) // 8
                        data = parse_xp(vm.monitor(f"xp /{words}gx 0x{physical:x}"), physical, words)
                        for key in keys:
                            symbol = self.symbols[key]
                            value = data[symbol.address - start:symbol.address - start + symbol.size]
                            result[key] = (list(value) if key == "audio_ready" else
                                           int.from_bytes(value, byteorder="little"))
                    except (OSError, ValueError, RuntimeError, TimeoutError, AssertionError) as error:
                        if len(diagnostics) < 3:
                            diagnostics.append("audio probe read: " + _diagnostic(error))
                        # A dead monitor would otherwise repeat its full timeout.
                        if not isinstance(error, ValueError):
                            break
            except (OSError, ValueError) as error:
                diagnostics.append("audio probe ELF: " + _diagnostic(error))
        result["available"] = all(result[key] is not None for key in _SYMBOLS)
        result["diagnostics"] = diagnostics[:3]
        result["host_done_mono_ns"] = time.monotonic_ns()
        result["snapshot_duration_ns"] = result["host_done_mono_ns"] - started
        return result


class _OfflineFixtures(unittest.TestCase):
    def setUp(self):
        self.addresses = {key: 0xffffffff80000000 + (0x100 if key == "render_underruns" else
                                                  0x2000 + index * 8)
                          for index, key in enumerate(_SYMBOLS)}
        self.nm = "\n".join(f"{self.addresses[key]:016x} {size:016x} b {name}"
                            for key, (name, size) in _SYMBOLS.items())

    def test_symbols_and_schema_rejection(self):
        self.assertEqual(parse_symbols(self.nm)["audio_position"].size, 4)
        for invalid in (self.nm + "\n" + self.nm, self.nm.replace("0000000000000004", "0000000000000008"), ""):
            with self.assertRaises(ValueError):
                parse_symbols(invalid)

    def test_monitor_parsers(self):
        self.assertEqual(parse_gva2gpa("echo\r\n\x1b[K gpa: 0x12345000\r\n"), 0x12345000)
        self.assertEqual(parse_xp("0000000012345000: 0x0000000000000009 0x0123456789abcdef\r\n",
                                  0x12345000, 2), struct.pack("<QQ", 9, 0x0123456789abcdef))
        for invalid in ("No cpu", "Unmapped", "gpa: 0x20000000000000", "gpa: 0x1\ngpa: 0x2"):
            with self.assertRaises(ValueError):
                parse_gva2gpa(invalid)
        for invalid in ("0000000012345000: Cannot access memory", "0000000012345000: 0x0000000000000009",
                        "0000000012346000: 0x0000000000000009 0x0000000000000000"):
            with self.assertRaises(ValueError):
                parse_xp(invalid, 0x12345000, 2)

    def test_live_interface_and_cached_translation(self):
        import json
        addresses = self.addresses
        memory = {}
        for index, key in enumerate(_SYMBOLS):
            size = _SYMBOLS[key][1]
            physical = addresses[key] - 0xffffffff80000000
            data = bytes([0, 1, 0, 1, 0, 1, 0, 1]) if key == "audio_ready" else (100 + index).to_bytes(size, "little")
            memory.update({physical + offset: value for offset, value in enumerate(data)})

        class VM:
            def __init__(self):
                self.commands = []

            def monitor(self, command):
                self.commands.append(command)
                if command.startswith("gva2gpa "):
                    return f"gpa: 0x{int(command.split()[1], 16) - 0xffffffff80000000:x}\n"
                match = re.fullmatch(r"xp /(\d+)gx 0x([0-9a-f]+)", command)
                assert match, command
                count, address = int(match[1]), int(match[2], 16)
                return "\n".join(f"{address + offset * 8:016x}: 0x" + bytes(
                    memory.get(address + offset * 8 + byte, 0) for byte in range(8))[::-1].hex()
                    for offset in range(count))

        vm = VM()
        probe = AudioLatencyProbe(_nm_output=self.nm)
        first = probe.snapshot(vm)
        self.assertTrue(first["available"], first)
        self.assertEqual(first["render_underruns"], 100)
        self.assertEqual(first["audio_position"], 105)
        self.assertEqual(first["audio_ready"], [0, 1, 0, 1, 0, 1, 0, 1])
        self.assertIsNone(first["backend_max_service_gap_ns"])
        self.assertEqual(first["diagnostics"], [])
        self.assertEqual(len(vm.commands), 4)
        self.assertGreaterEqual(first["host_done_mono_ns"], first["host_mono_ns"])
        json.dumps(first)
        second = probe.snapshot(vm)
        self.assertTrue(second["available"])
        self.assertEqual(len(vm.commands), 6)  # Two translations are reused.
        self.assertTrue(all(command.startswith(("gva2gpa ", "xp /")) for command in vm.commands))

    def test_bounded_failure(self):
        class VM:
            def monitor(self, command):
                return "Cannot access memory " + "x" * 20000

        result = AudioLatencyProbe(_nm_output=self.nm).snapshot(VM())
        self.assertFalse(result["available"])
        self.assertLessEqual(len(result["diagnostics"]), 3)
        self.assertTrue(all(len(message) < 300 for message in result["diagnostics"]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="run offline monitor fixtures")
    options = parser.parse_args()
    if options.self_test:
        unittest.main(argv=[__file__])
    else:
        parser.error("import AudioLatencyProbe from the existing VM runner, or use --self-test")
