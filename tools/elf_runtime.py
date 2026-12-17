"""Inspect ELF dependency closures inside a guest root, without executing them.

Absolute symlinks are resolved inside the image. Host ldd, ld.so.cache and
LD_LIBRARY_PATH must never make a missing image library appear available.
"""
from __future__ import annotations

from collections import deque
from pathlib import Path, PurePosixPath
import struct


class GuestRoot:
    def __init__(self, root: Path):
        self.root = root.resolve()

    def resolve(self, name: str) -> tuple[str, Path]:
        pending = deque(PurePosixPath("/" + name.lstrip("/")).parts[1:])
        parts: list[str] = []
        links = 0
        while pending:
            part = pending.popleft()
            if part in ("", "."):
                continue
            if part == "..":
                if parts:
                    parts.pop()
                continue
            candidate = self.root.joinpath(*parts, part)
            if candidate.is_symlink():
                links += 1
                if links > 40:
                    raise ValueError(f"symlink cycle in image: {name}")
                target = candidate.readlink().as_posix()
                if target.startswith("/"):
                    parts.clear()
                pending.extendleft(reversed(PurePosixPath(target).parts))
                if pending and pending[0] == "/":
                    pending.popleft()
            else:
                if not candidate.exists():
                    raise FileNotFoundError(f"missing image file: {name}")
                parts.append(part)
        return "/" + "/".join(parts), self.root.joinpath(*parts)


class Elf:
    def __init__(self, data: bytes):
        self.data = data
        if len(data) < 64 or data[:6] != b"\x7fELF\x02\x01":
            raise ValueError("expected little-endian ELF64")
        if self.unpack("H", 18)[0] != 62:
            raise ValueError("expected x86_64 ELF")
        phoff = self.unpack("Q", 32)[0]
        phsize, phnum = self.unpack("HH", 54)
        if phnum > 4096 or (phnum and phsize != 56):
            raise ValueError("invalid ELF program headers")
        self.headers = [self.unpack("IIQQQQQQ", phoff + i * phsize) for i in range(phnum)]
        self.interpreter = None
        self.dynamic: dict[int, list[int]] = {}
        for kind, _, offset, _, _, size, _, _ in self.headers:
            self.slice(offset, size)
            if kind == 3:
                self.interpreter = self.string(offset)
            if kind == 2:
                for position in range(offset, offset + size, 16):
                    tag, value = self.unpack("qQ", position)
                    if tag == 0:
                        break
                    self.dynamic.setdefault(tag, []).append(value)
        self.strtab = self.address(self.value(5)) if 5 in self.dynamic else 0
        self.needed = [self.dynstr(v) for v in self.dynamic.get(1, [])]
        self.soname = self.dynstr(self.value(14)) if 14 in self.dynamic else None
        self.runpath = self.dynstr(self.value(29)).split(":") if 29 in self.dynamic else []
        self.rpath = self.dynstr(self.value(15)).split(":") if 15 in self.dynamic else []
        self.requires: dict[str, set[str]] = {}
        self.provides: set[str] = set()
        if 0x6ffffffe in self.dynamic:
            position = self.address(self.value(0x6ffffffe))
            for _ in range(self.count(0x6fffffff)):
                _, count, name, aux, following = self.unpack("HHIII", position)
                required = self.requires.setdefault(self.dynstr(name), set())
                entry = position + aux
                if count > 65536:
                    raise ValueError("invalid ELF version requirement count")
                for _ in range(count):
                    _, flags, _, version, next_aux = self.unpack("IHHII", entry)
                    if not flags & 2:  # VER_FLG_WEAK is optional.
                        required.add(self.dynstr(version))
                    entry += next_aux
                position += following
        if 0x6ffffffc in self.dynamic:
            position = self.address(self.value(0x6ffffffc))
            for _ in range(self.count(0x6ffffffd)):
                _, _, _, _, _, aux, following = self.unpack("HHHHIII", position)
                name, _ = self.unpack("II", position + aux)
                self.provides.add(self.dynstr(name))
                position += following

    def slice(self, offset: int, size: int) -> bytes:
        if offset < 0 or size < 0 or offset + size > len(self.data):
            raise ValueError("ELF range exceeds file")
        return self.data[offset:offset + size]

    def unpack(self, layout: str, offset: int) -> tuple:
        return struct.unpack("<" + layout, self.slice(offset, struct.calcsize("<" + layout)))

    def string(self, offset: int) -> str:
        if not 0 <= offset < len(self.data):
            raise ValueError("invalid ELF string offset")
        end = self.data.find(b"\0", offset)
        if end < 0:
            raise ValueError("unterminated ELF string")
        return self.data[offset:end].decode("utf-8")

    def dynstr(self, offset: int) -> str:
        if offset >= self.value(10):
            raise ValueError("ELF dynamic string exceeds table")
        return self.string(self.strtab + offset)

    def value(self, tag: int) -> int:
        return self.dynamic.get(tag, [0])[0]

    def count(self, tag: int) -> int:
        count = self.value(tag)
        if count > 65536:
            raise ValueError("ELF version table exceeds limit")
        return count

    def address(self, value: int) -> int:
        for kind, _, offset, address, _, size, _, _ in self.headers:
            if kind == 1 and address <= value < address + size:
                return offset + value - address
        raise ValueError(f"unmapped ELF address: {value:#x}")

    @classmethod
    def read(cls, path: Path) -> Elf | None:
        with path.open("rb") as stream:
            header = stream.read(64)
            if header[:4] != b"\x7fELF":
                return None
            if len(header) < 64:
                raise ValueError(f"truncated ELF header: {path}")
            # Relocatable objects and their vendored sources are not programs.
            if header[16:18] == b"\x01\0":
                return None
            return cls(header + stream.read())


def validate_closure(root: Path, programs: list[str], defaults: tuple[str, ...]) -> dict[str, list[str]]:
    guest = GuestRoot(root)
    cache: dict[str, Elf] = {}
    checked: dict[str, list[str]] = {}
    visited: set[tuple[str, tuple[str, ...]]] = set()

    def read(name: str) -> tuple[str, Elf]:
        resolved, path = guest.resolve(name)
        if resolved not in cache:
            binary = Elf.read(path)
            if binary is None:
                raise ValueError(f"not an ELF dependency: {name}")
            cache[resolved] = binary
        return resolved, cache[resolved]

    def visit(name: str, inherited: tuple[str, ...] = ()) -> None:
        resolved, binary = read(name)
        context = (resolved, inherited)
        if context in visited:
            return
        visited.add(context)  # Cycles in the dependency graph are permitted.
        checked.setdefault(resolved, [])
        if binary.interpreter:
            visit(binary.interpreter)
        origin = str(PurePosixPath(resolved).parent)
        paths = binary.runpath or (binary.rpath + list(inherited))
        search = [p.replace("${ORIGIN}", origin).replace("$ORIGIN", origin)
                  .replace("${LIB}", "lib64").replace("$LIB", "lib64") for p in paths]
        if any(not path.startswith("/") or "$" in path for path in search):
            raise ValueError(f"non-deterministic ELF search path: {name}: {paths}")
        inherited_next = tuple(dict.fromkeys(search)) if not binary.runpath else inherited
        for needed in binary.needed:
            candidates = [needed] if "/" in needed else [p + "/" + needed for p in (*search, *defaults)]
            selected = None
            for candidate in candidates:
                try:
                    dependency, provider = read(candidate)
                    selected = dependency
                    break
                except FileNotFoundError:
                    continue
            if selected is None:
                raise ValueError(f"{name}: missing dependency {needed} in image")
            missing = binary.requires.get(needed, set()) - provider.provides
            if missing:
                raise ValueError(f"{name}: {selected} lacks versions {', '.join(sorted(missing))}")
            checked[resolved].append(selected)
            visit(selected, inherited_next)

    for name in programs:
        visit(name)
    return checked
