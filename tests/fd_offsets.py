"""Build and verify real Linux FD-sharing and shell-redirection regressions."""
import hashlib
from pathlib import Path
import shlex
import subprocess

CASES = ("dup", "independent_open", "positioned_io", "fork_exec_redirect", "concurrent_writes", "shared_reads")
FRAGMENT = "cat-line-1\ncat-line-2\n"
REDIRECT = "parent-before\n" + FRAGMENT + "exec-child-out\nexec-child-err\nparent-after\n"
FORK_LOG = b"parent-before\nchild-stdout\nchild-stderr\nchild-after-close\nparent-after\n"


def build_probe(source, destination):
    subprocess.run(["clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-ffreestanding",
                    "-fno-builtin", "-fno-stack-protector", "-fno-pie", "-nostdlib", "-static",
                    "-Wl,--build-id=none", str(source), "-o", str(destination)], check=True)
    binary = bytearray(destination.read_bytes())
    binary[7] = 3  # GNU/Linux OSABI selects the guest's Linux syscall table.
    destination.write_bytes(binary)
    destination.chmod(0o755)


def guest_checks(home=Path("/users/runtimeprobe")):
    def path(name):
        return shlex.quote(str(home / name))
    return (
        f"{path('linux-fd-offsets')} {path('fd-offset-out')} > {path('fd-offsets.txt')} 2>&1\n"
        f"printf '%s\\n' $? > {path('fd-offsets.status')}\n"
        "(\n"
        "  printf 'parent-before\\n'\n"
        f"  cat {path('fd-fragment.txt')}\n"
        "  /usr/bin/bash -c 'printf \"exec-child-out\\n\"; printf \"exec-child-err\\n\" >&2'\n"
        "  printf 'parent-after\\n'\n"
        f") > {path('fd-redirect.log')} 2>&1\n"
        f"printf '%s\\n' $? > {path('fd-redirect.status')}\n"
    )


def check_output(output):
    lines = output.splitlines()
    assert lines == ["FD_CASE_PASS " + name for name in CASES] + ["FD_OFFSETS_PASS cases=6"], \
        "missing, repeated, or failed FD case"
    return list(CASES)


def inspect_outputs(home):
    for name in ("fd-offsets", "fd-redirect"):
        assert (home / (name + ".status")).read_text().strip() == "0", name + " failed"
    cases = check_output((home / "fd-offsets.txt").read_text())
    assert (home / "fd-redirect.log").read_text() == REDIRECT, "parent/child redirected log overwritten"
    data = home / "fd-offset-out"
    assert (data / "dup.dat").read_bytes() == b"AZCD!", "duplicated FD file contents"
    assert (data / "fork.log").read_bytes() == FORK_LOG, "fork/exec stdout/stderr log overwritten"
    assert (data / "read.dat").read_bytes() == b"0123456789", "shared read source changed"
    records = (data / "concurrent.log").read_bytes()
    expected = {f"{role}:{index:02}".encode() + bytes([ord('A') + role]) * 27 + b"\n"
                for role in range(3) for index in range(100)}
    assert len(records) == 300 * 32, "missing concurrent writes"
    actual = [records[index:index + 32] for index in range(0, len(records), 32)]
    assert len(set(actual)) == 300 and set(actual) == expected, "torn, repeated, or overwritten concurrent record"
    return {"cases": cases, "concurrent_records": len(actual),
            "file_sha256": {path.name: hashlib.sha256(path.read_bytes()).hexdigest()
                            for path in sorted(data.iterdir()) if path.is_file()},
            "redirect_sha256": hashlib.sha256((home / "fd-redirect.log").read_bytes()).hexdigest()}
