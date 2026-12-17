"""Read actual GUI windows/focus via HMP without stopping or modifying the guest.

    probe = GuiWindowProbe(module=ROOT / "out/graphics.sys", serial=vm.serial())
    state = probe.snapshot(vm)
    focus = probe.read_focus(vm)  # One xp after its permanent-page translation is cached.
    pointer = probe.read_pointer(vm)  # Two small xp reads; no window snapshot is needed.

DWARF layout discovery runs against the ELF only. Snapshots check the lifetime
creation gate, list head/count, focus and every traversed next link at both
ends. They remain best-effort observations: HMP does not acquire a guest lock.
Call snapshot again after a create/close before using read_focus's cached title.
"""
import argparse
from pathlib import Path
import re
import struct
import subprocess
import time
import unittest

try:
    from .audio_latency_probe import _diagnostic, parse_gva2gpa, parse_xp
except ImportError:
    from audio_latency_probe import _diagnostic, parse_gva2gpa, parse_xp

ROOT = Path(__file__).resolve().parents[1]
_FIELDS = {
    "WINDOWLS": ("w_sheet", "title", "number", "width", "height", "next", "type"),
    "XWM_INFO": ("win_num", "start"),
    "SHEET": ("bx", "by", "width", "height", "type"),
    "mouse_dec": ("sht_now", "btn", "last_btn"),
}
_EXPECTED_WIDTHS = {"WINDOWLS": (8, 256, 2, 4, 4, 8, 8), "XWM_INFO": (2, 8),
                    "SHEET": (4, 4, 4, 4, 4), "mouse_dec": (8, 4, 4)}
_SYMBOL_WIDTHS = {"xwmii": 8, "ms_dec": None, "window_create_owner": 8, "window_create_lock": 1,
                  "mouse_x": 4, "mouse_y": 4}


def parse_module_base(serial):
    matches = re.findall(r"(?:Loaded shared object: /\S*/graphics\.sys|Loaded kernel module: graphics) "
                         r"at 0x([0-9a-fA-F]+)", serial)
    addresses = {int(value, 16) for value in matches}
    if len(addresses) != 1:
        raise ValueError("serial must identify exactly one loaded graphics.sys base")
    address = addresses.pop()
    if address < 0xffff800000000000 or address % 4096:
        raise ValueError("graphics.sys module base is not a canonical kernel page")
    return address


def dwarf_commands():
    commands = ["set language c++"]
    for name, fields in _FIELDS.items():
        commands.append(f'printf "GUI_SCHEMA {name}.size %llu\\n", (unsigned long long)sizeof({name})')
        for field in fields:
            commands.append(f'printf "GUI_SCHEMA {name}.{field}.offset %llu\\n", '
                            f'(unsigned long long)&(({name} *)0)->{field}')
            commands.append(f'printf "GUI_SCHEMA {name}.{field}.size %llu\\n", '
                            f'(unsigned long long)sizeof((({name} *)0)->{field})')
    return commands


def parse_schema(output):
    values = {}
    for key, raw in re.findall(r"(?m)^GUI_SCHEMA ([A-Za-z0-9_.]+) ([0-9]+)$", output):
        if key in values:
            raise ValueError("duplicate DWARF schema value: " + key)
        values[key] = int(raw)
    schema = {}
    for name, fields in _FIELDS.items():
        size = values.get(name + ".size", 0)
        if not 8 <= size <= 4096:
            raise ValueError("missing or unreasonable DWARF structure: " + name)
        entry = {"size": size, "fields": {}}
        for field, width in zip(fields, _EXPECTED_WIDTHS[name]):
            prefix = name + "." + field
            offset = values.get(prefix + ".offset", -1)
            if values.get(prefix + ".size") != width or not 0 <= offset <= size - width:
                raise ValueError("invalid DWARF field: " + prefix)
            entry["fields"][field] = {"offset": offset, "size": width}
        schema[name] = entry
    return schema


def parse_module_symbols(output, schema):
    result = {}
    for line in output.splitlines():
        match = re.fullmatch(r"\s*([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+([A-Za-z])\s+(\S+)\s*", line)
        if not match or match[4] not in _SYMBOL_WIDTHS:
            continue
        name, address, size = match[4], int(match[1], 16), int(match[2], 16)
        width = schema["mouse_dec"]["size"] if name == "ms_dec" else _SYMBOL_WIDTHS[name]
        if name in result or size != width or match[3] not in "bBdD" or not 0 <= address < 1 << 31:
            raise ValueError("unexpected graphics.sys symbol: " + name)
        result[name] = address
    if set(result) != set(_SYMBOL_WIDTHS):
        raise ValueError("graphics.sys lacks the expected window/focus/gate symbols")
    return result


def identify_app(title):
    lowered = title.casefold()
    if "xphoton" in lowered:
        return "xphoton"
    for app, names in (("taskmgr", ("任务管理器", "task manager")),
                       ("fmanager", ("文件管理器", "file manager")),
                       ("calc", ("计算器", "calculator"))):
        if any(name in lowered for name in names):
            return app
    return title


class GuiWindowProbe:
    def __init__(self, module=None, serial=None, *, module_base=None, gdb="gdb", nm="nm", max_windows=64,
                 _schema_output=None, _nm_output=None):
        self.module = Path(module or ROOT / "out/graphics.sys")
        self.base = module_base
        self.max_windows = min(max(int(max_windows), 1), 128)
        self._errors = []
        self._physical_pages = {}
        self._vm_key = None
        self._known_windows = {}
        self._identity_time = None
        self._identity = None
        try:
            if self.base is None:
                self.base = parse_module_base(serial or "")
            if self.base < 0xffff800000000000 or self.base % 4096:
                raise ValueError("invalid graphics.sys module base")
            if _schema_output is None:
                header = self.module.read_bytes()[:64]
                if (header[:6] != b"\x7fELF\x02\x01" or struct.unpack_from("<HH", header, 16) != (3, 62)):
                    raise ValueError("graphics.sys must be a little-endian x86_64 ET_DYN ELF")
                metadata = self.module.stat()
                self._identity = (metadata.st_size, metadata.st_mtime_ns)
                arguments = [gdb, "-nx", "-nh", "-batch", str(self.module)]
                for command in dwarf_commands():
                    arguments.extend(["-ex", command])
                _schema_output = subprocess.run(arguments, capture_output=True, text=True,
                                                check=True, timeout=20).stdout
            self.schema = parse_schema(_schema_output)
            if _nm_output is None:
                _nm_output = subprocess.run([nm, "-a", "-S", "-C", str(self.module)], capture_output=True,
                                             text=True, check=True, timeout=15).stdout
            self.symbols = {name: self.base + rva for name, rva in parse_module_symbols(_nm_output, self.schema).items()}
        except (OSError, ValueError, struct.error, subprocess.SubprocessError) as error:
            self._errors.append("GUI probe initialization: " + _diagnostic(error))

    def _bind(self, vm):
        if self._identity is not None:
            metadata = self.module.stat()
            if (metadata.st_size, metadata.st_mtime_ns) != self._identity:
                raise ValueError("graphics.sys changed after probe initialization")
        key = (id(vm), getattr(getattr(vm, "process", None), "pid", None))
        if key != self._vm_key:
            self._physical_pages.clear()
            self._known_windows.clear()
            self._identity_time = None
            self._vm_key = key

    def _read(self, vm, address, size):
        if address < 0xffff800000000000 or not 0 < size <= 4096 or address + size >= 1 << 64:
            raise ValueError("invalid bounded kernel read")
        start, end = address & ~7, (address + size + 7) & ~7
        result = bytearray()
        for_page = start
        while for_page < end:
            page = for_page & ~4095
            if page not in self._physical_pages:
                physical = parse_gva2gpa(vm.monitor(f"gva2gpa 0x{page:x}"))
                if physical % 4096:
                    raise ValueError("unaligned permanent kernel-page translation")
                self._physical_pages[page] = physical
            count = min(end - for_page, 4096 - (for_page - page), 256)
            physical = self._physical_pages[page] + for_page - page
            result.extend(parse_xp(vm.monitor(f"xp /{count // 8}gx 0x{physical:x}"), physical, count // 8))
            for_page += count
        return bytes(result[address - start:address - start + size])

    def _value(self, data, name, field, *, signed=False):
        metadata = self.schema[name]["fields"][field]
        offset, size = metadata["offset"], metadata["size"]
        value = data[offset:offset + size]
        if len(value) != size:
            raise ValueError("truncated GUI structure field")
        return int.from_bytes(value, "little", signed=signed)

    def _pointer(self, vm, address):
        value = int.from_bytes(self._read(vm, address, 8), "little")
        if value and (value < 0xffff800000000000 or value % 8):
            raise ValueError("invalid kernel GUI pointer")
        return value

    def _gate(self, vm):
        owner, locked = self.symbols["window_create_owner"], self.symbols["window_create_lock"]
        start, end = min(owner, locked), max(owner + 8, locked + 1)
        if end - start <= 256:
            data = self._read(vm, start, end - start)
            return (int.from_bytes(data[owner - start:owner - start + 8], "little"), data[locked - start])
        return self._pointer(vm, owner), self._read(vm, locked, 1)[0]

    def _head(self, vm, manager):
        size = max(field["offset"] + field["size"] for field in self.schema["XWM_INFO"]["fields"].values())
        data = self._read(vm, manager, size)
        return self._value(data, "XWM_INFO", "start"), self._value(data, "XWM_INFO", "win_num")

    def _focus(self, vm):
        return self._pointer(vm, self.symbols["ms_dec"] + self.schema["mouse_dec"]["fields"]["sht_now"]["offset"])

    def read_pointer(self, vm):
        """Read absolute mouse_x/y and consumed/current button masks (1=L,2=R,4=M).

        ms_dec.x/y are PS/2 packet deltas and must never drive screen targeting.
        Only btn/last_btn come from ms_dec. No guest state or cursor is changed.
        """
        started = time.monotonic_ns()
        fields = ("x", "y", "btn", "last_btn")
        result = {"host_mono_ns": started, "available": False, **{field: None for field in fields},
                  "coordinate_source": "mouse_x/mouse_y (absolute screen coordinates)",
                  "button_source": "ms_dec.btn/ms_dec.last_btn", "diagnostics": list(self._errors)}
        if not self._errors:
            try:
                self._bind(vm)
                coordinates = {field: self.symbols["mouse_" + field] for field in ("x", "y")}
                buttons = {field: self.symbols["ms_dec"] + self.schema["mouse_dec"]["fields"][field]["offset"]
                           for field in ("btn", "last_btn")}
                for addresses in (coordinates, buttons):
                    start = min(addresses.values())
                    end = max(addresses.values()) + 4
                    # The current globals and button fields form two adjacent
                    # int pairs. Reject a changed layout instead of issuing a
                    # large dump during every cursor feedback step.
                    if end - start != 8 or start // 4096 != (end - 1) // 4096:
                        raise ValueError("pointer fields no longer form a bounded adjacent pair")
                    data = self._read(vm, start, end - start)
                    for field, address in addresses.items():
                        result[field] = int.from_bytes(data[address - start:address - start + 4], "little",
                                                       signed=field in ("x", "y"))
                result["available"] = True
            except (OSError, ValueError, RuntimeError, TimeoutError, AssertionError) as error:
                result["diagnostics"] = ["GUI pointer: " + _diagnostic(error)]
        result["host_done_mono_ns"] = time.monotonic_ns()
        result["snapshot_duration_ns"] = result["host_done_mono_ns"] - started
        return result

    def read_focus(self, vm):
        started = time.monotonic_ns()
        result = {"host_mono_ns": started, "available": False, "sheet": None, "window": None,
                  "title": None, "app": None, "identity_snapshot_host_mono_ns": self._identity_time,
                  "diagnostics": list(self._errors)}
        if not self._errors:
            try:
                self._bind(vm)
                sheet = self._focus(vm)
                known = self._known_windows.get(sheet, {})
                result.update(available=True, sheet=sheet, window=known.get("window"), title=known.get("title"),
                              app=known.get("app"), identity_snapshot_host_mono_ns=self._identity_time)
            except (OSError, ValueError, RuntimeError, TimeoutError, AssertionError) as error:
                result["diagnostics"] = ["GUI focus: " + _diagnostic(error)]
        result["host_done_mono_ns"] = time.monotonic_ns()
        return result

    def snapshot(self, vm, *, include_fullscreen=False):
        started = time.monotonic_ns()
        result = {"host_mono_ns": started, "available": False, "windows": [], "focus_sheet": None,
                  "focus_window": None, "diagnostics": list(self._errors), "attempts": 0}
        if not self._errors:
            for attempt in range(1, 4):
                result["attempts"] = attempt
                try:
                    self._bind(vm)
                    if self._gate(vm) != (0, 0):
                        raise ValueError("window lifetime gate is busy")
                    manager = self._pointer(vm, self.symbols["xwmii"])
                    if not manager:
                        raise ValueError("window manager is not initialized")
                    head = self._head(vm, manager)
                    focus = self._focus(vm)
                    pointer, visited, links, windows = head[0], set(), [], []
                    fields = self.schema["WINDOWLS"]["fields"]
                    size = max(field["offset"] + field["size"] for field in fields.values())
                    while pointer:
                        if pointer in visited or len(visited) >= self.max_windows:
                            raise ValueError("cyclic or oversized GUI window list")
                        visited.add(pointer)
                        data = self._read(vm, pointer, size)
                        following = self._value(data, "WINDOWLS", "next")
                        links.append((pointer + fields["next"]["offset"], following))
                        sheet = self._value(data, "WINDOWLS", "w_sheet")
                        kind = self._value(data, "WINDOWLS", "type")
                        # Ordinary probes retain their original normal-window
                        # scope. Fullscreen acceptance must opt in explicitly;
                        # fullscreen nodes need not have a title in this ABI.
                        if (kind == 0 or (include_fullscreen and kind == 2)) and sheet:
                            title_metadata = fields["title"]
                            title = data[title_metadata["offset"]:title_metadata["offset"] + title_metadata["size"]]
                            title = title.split(b"\0", 1)[0].decode("utf-8", errors="replace")
                            sheet_data = self._read(vm, sheet, self.schema["SHEET"]["size"])
                            geometry = {field: self._value(sheet_data, "SHEET", field, signed=field in ("bx", "by"))
                                        for field in ("bx", "by", "width", "height")}
                            if not 1 <= geometry["width"] <= 32768 or not 1 <= geometry["height"] <= 32768:
                                raise ValueError("invalid observed window geometry")
                            windows.append({"window": pointer, "sheet": sheet,
                                            "id": self._value(data, "WINDOWLS", "number"), "type": kind,
                                            "title": title, "app": identify_app(title), "geometry": geometry,
                                            "content_width": self._value(data, "WINDOWLS", "width"),
                                            "content_height": self._value(data, "WINDOWLS", "height"),
                                            "sheet_type": self._value(sheet_data, "SHEET", "type")})
                        pointer = following
                    for address, expected in links:
                        if self._pointer(vm, address) != expected:
                            raise ValueError("window list changed while being sampled")
                    if (self._pointer(vm, self.symbols["xwmii"]) != manager or self._head(vm, manager) != head or
                            self._focus(vm) != focus or self._gate(vm) != (0, 0)):
                        raise ValueError("GUI snapshot bookends changed")
                    self._known_windows = {window["sheet"]: window for window in windows}
                    self._identity_time = started
                    result.update(available=True, windows=windows, focus_sheet=focus,
                                  focus_window=self._known_windows.get(focus), diagnostics=[])
                    break
                except (OSError, ValueError, RuntimeError, TimeoutError, AssertionError) as error:
                    result["diagnostics"] = ["GUI snapshot: " + _diagnostic(error)]
                    if not isinstance(error, ValueError):
                        break
        result["host_done_mono_ns"] = time.monotonic_ns()
        result["snapshot_duration_ns"] = result["host_done_mono_ns"] - started
        return result


class _Fixtures(unittest.TestCase):
    BASE = 0xffffffffb0039000

    def schema(self):
        actual = {
            "WINDOWLS": (376, (0, 8, 264, 268, 272, 304, 312)),
            "XWM_INFO": (96, (0, 8)), "SHEET": (56, (16, 20, 24, 28, 32)),
            "mouse_dec": (208, (176, 16, 20)),
        }
        rows = []
        for name, (size, offsets) in actual.items():
            rows.append(f"GUI_SCHEMA {name}.size {size}")
            for field, offset, width in zip(_FIELDS[name], offsets, _EXPECTED_WIDTHS[name]):
                rows.extend([f"GUI_SCHEMA {name}.{field}.offset {offset}", f"GUI_SCHEMA {name}.{field}.size {width}"])
        return "\n".join(rows)

    def probe_vm(self):
        symbols = {"xwmii": 0x8000, "ms_dec": 0x9000, "window_create_owner": 0xa000, "window_create_lock": 0xa008,
                   "mouse_x": 0x90d0, "mouse_y": 0x90d4}
        nm = "\n".join(f"{rva:016x} {208 if name == 'ms_dec' else _SYMBOL_WIDTHS[name]:016x} b {name}"
                       for name, rva in symbols.items())
        probe = GuiWindowProbe(module_base=self.BASE, _schema_output=self.schema(), _nm_output=nm)
        memory, commands = {}, []

        def put(address, value, size=8):
            data = value if isinstance(value, bytes) else value.to_bytes(size, "little", signed=value < 0)
            memory.update({address + index: byte for index, byte in enumerate(data)})

        manager, window, sheet = self.BASE + 0x10000, self.BASE + 0x11000, self.BASE + 0x12000
        put(self.BASE + symbols["xwmii"], manager)
        put(manager, 1, 2)
        put(manager + 8, window)
        put(window, sheet)
        put(window + 8, "文件管理器".encode() + b"\0")
        put(window + 264, 17, 2)
        put(window + 268, 777, 4)
        put(window + 272, 555, 4)
        put(sheet + 16, -12, 4)
        put(sheet + 20, 37, 4)
        put(sheet + 24, 801, 4)
        put(sheet + 28, 602, 4)
        put(self.BASE + symbols["ms_dec"] + 176, sheet)
        base = self.BASE

        class VM:
            def monitor(self, command):
                commands.append(command)
                if command.startswith("gva2gpa "):
                    return f"gpa: 0x{int(command.split()[1], 16) - base:x}\n"
                match = re.fullmatch(r"xp /(\d+)gx 0x([0-9a-f]+)", command)
                assert match, command
                count, physical = int(match[1]), int(match[2], 16)
                return "\n".join(f"{physical + offset * 8:016x}: 0x" + bytes(
                    memory.get(base + physical + offset * 8 + byte, 0) for byte in range(8))[::-1].hex()
                    for offset in range(count))

        return probe, VM(), put, commands, symbols, window, sheet

    def test_schema_and_base(self):
        self.assertEqual(parse_schema(self.schema())["WINDOWLS"]["fields"]["next"]["offset"], 304)
        serial = "Loaded shared object: /system/mod/graphics.sys at 0xffffffffb0039000\n"
        serial += "Loaded kernel module: graphics at 0xffffffffb0039000\n"
        self.assertEqual(parse_module_base(serial), self.BASE)
        for bad in ("", serial + "Loaded kernel module: graphics at 0xffffffffb0099000\n"):
            with self.assertRaises(ValueError):
                parse_module_base(bad)
        with self.assertRaises(ValueError):
            parse_schema(self.schema().replace("WINDOWLS.title.size 256", "WINDOWLS.title.size 128"))

    def test_snapshot_actual_geometry_and_one_read_focus(self):
        import json
        probe, vm, put, commands, symbols, window, sheet = self.probe_vm()
        state = probe.snapshot(vm)
        self.assertTrue(state["available"], state)
        self.assertEqual(state["focus_window"]["window"], window)
        self.assertEqual(state["focus_window"]["app"], "fmanager")
        self.assertEqual(state["focus_window"]["geometry"], {"bx": -12, "by": 37, "width": 801, "height": 602})
        self.assertEqual(state["focus_window"]["content_width"], 777)
        before = len(commands)
        focus = probe.read_focus(vm)
        self.assertTrue(focus["available"], focus)
        self.assertEqual(focus["sheet"], sheet)
        self.assertEqual(focus["app"], "fmanager")
        self.assertEqual(len(commands), before + 1)
        self.assertTrue(commands[-1].startswith("xp /1gx "))
        self.assertTrue(all(command.startswith(("gva2gpa ", "xp /")) for command in commands))
        json.dumps(state)

    def test_pointer_is_absolute_without_a_window_scan(self):
        probe, vm, put, commands, symbols, window, sheet = self.probe_vm()
        put(self.BASE + symbols["mouse_x"], 128, 4)
        put(self.BASE + symbols["mouse_y"], 557, 4)
        put(self.BASE + symbols["ms_dec"] + 8, -31, 4)  # PS/2 delta must be ignored.
        put(self.BASE + symbols["ms_dec"] + 12, 7, 4)
        put(self.BASE + symbols["ms_dec"] + 16, 1, 4)
        put(self.BASE + symbols["ms_dec"] + 20, 0, 4)
        pointer = probe.read_pointer(vm)
        self.assertTrue(pointer["available"], pointer)
        self.assertEqual({key: pointer[key] for key in ("x", "y", "btn", "last_btn")},
                         {"x": 128, "y": 557, "btn": 1, "last_btn": 0})
        self.assertEqual(len(commands), 3)  # One page translation, then two 8-byte reads.
        self.assertEqual(probe._known_windows, {})
        before = len(commands)
        put(self.BASE + symbols["mouse_x"], 220, 4)
        put(self.BASE + symbols["mouse_y"], 646, 4)
        put(self.BASE + symbols["ms_dec"] + 16, 0, 4)
        pointer = probe.read_pointer(vm)
        self.assertEqual((pointer["x"], pointer["y"], pointer["btn"], pointer["last_btn"]), (220, 646, 0, 0))
        self.assertEqual(len(commands), before + 2)
        self.assertTrue(all(command.startswith("xp /1gx ") for command in commands[before:]))
        put(self.BASE + symbols["mouse_x"], -3, 4)
        self.assertEqual(probe.read_pointer(vm)["x"], -3)

    def test_fullscreen_observation_is_explicit_and_does_not_require_a_title(self):
        probe, vm, put, commands, symbols, window, sheet = self.probe_vm()
        put(window + 312, 2)  # XWIN_FULL_SCR
        put(window + 8, bytes(256))
        normal = probe.snapshot(vm)
        self.assertTrue(normal['available'], normal)
        self.assertEqual(normal['windows'], [])
        fullscreen = probe.snapshot(vm, include_fullscreen=True)
        self.assertTrue(fullscreen['available'], fullscreen)
        self.assertEqual(len(fullscreen['windows']), 1)
        self.assertEqual(fullscreen['windows'][0]['type'], 2)
        self.assertEqual(fullscreen['windows'][0]['title'], '')
        self.assertEqual(fullscreen['focus_window']['sheet'], sheet)

    def test_changed_bookend_retries_before_publishing(self):
        probe, vm, put, commands, symbols, window, sheet = self.probe_vm()
        original = vm.monitor
        changed = False

        def monitor(command):
            nonlocal changed
            response = original(command)
            if command.startswith("xp /32gx 0x11000") and not changed:
                put(self.BASE + 0x10000, 2, 2)
                changed = True
            return response

        vm.monitor = monitor
        state = probe.snapshot(vm)
        self.assertTrue(changed)
        self.assertTrue(state["available"], state)
        self.assertEqual(state["attempts"], 2)
        self.assertEqual(state["focus_window"]["window"], window)

    def test_gate_and_cycles_fail_bounded(self):
        probe, vm, put, commands, symbols, window, sheet = self.probe_vm()
        put(self.BASE + symbols["window_create_owner"], self.BASE + 0x20000)
        state = probe.snapshot(vm)
        self.assertFalse(state["available"])
        self.assertEqual(state["attempts"], 3)
        self.assertLess(len(state["diagnostics"][0]), 300)
        put(self.BASE + symbols["window_create_owner"], 0)
        put(window + 304, window)
        state = probe.snapshot(vm)
        self.assertFalse(state["available"])
        self.assertEqual(state["attempts"], 3)
        self.assertEqual(state["windows"], [])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    options = parser.parse_args()
    if options.self_test:
        unittest.main(argv=[__file__])
    else:
        parser.error("import GuiWindowProbe from a VM runner, or use --self-test")
