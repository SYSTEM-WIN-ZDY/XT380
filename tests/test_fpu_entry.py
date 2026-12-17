# SPDX-License-Identifier: Apache-2.0
"""Execute the production common entry with only privileged transitions mocked.

This is a host check of nested stack ownership, C call alignment and full legacy
FPU preservation. Native QEMU probes must additionally cover the actual #PF,
syscall and timer transitions.
"""
import platform
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

struct alignas(16) Context { unsigned char bytes[512]; };
extern "C" void host_invoke(const Context *, Context *, void (*)(void *, uint64_t));
extern "C" void host_sse_clobber(void *, uint64_t);
static Context inner_before, inner_after;

static Context pattern(unsigned char seed)
{
    Context saved = {}, result = {};
    uint32_t mxcsr = 0x3f80; // Valid non-default rounding control.
    asm volatile("fxsave64 %0\n\tfninit\n\tfld1\n\tfldpi\n\tfldln2\n\t"
                 "ldmxcsr %2\n\tfxsave64 %1\n\tfxrstor64 %0"
                 : "+m"(saved), "+m"(result) : "m"(mxcsr) : "memory");
    for (unsigned i = 160; i < 416; ++i) result.bytes[i] = seed + i * 7;
    return result;
}

static void check(const Context &before, const Context &after)
{
    assert(memcmp(before.bytes, after.bytes, 5) == 0); // x87 control/status/tag.
    assert(memcmp(before.bytes + 24, after.bytes + 24, 4) == 0); // MXCSR.
    for (unsigned i = 0; i < 8; ++i)
        assert(memcmp(before.bytes + 32 + i * 16, after.bytes + 32 + i * 16, 10) == 0);
    assert(memcmp(before.bytes + 160, after.bytes + 160, 256) == 0); // XMM0-15.
}

extern "C" void nested_handler(void *, uint64_t)
{
    host_invoke(&inner_before, &inner_after, host_sse_clobber);
    check(inner_before, inner_after);
    host_sse_clobber(nullptr, 0);
}

int main()
{
    Context before = pattern(0x31), after = {};
    inner_before = pattern(0x79);
    for (unsigned i = 0; i < 100; ++i)
    {
        host_invoke(&before, &after, host_sse_clobber);
        check(before, after);
        host_invoke(&before, &after, nested_handler);
        check(before, after);
    }
    puts("Production exception entry preserves XMM0-15/x87/MXCSR across nested C handlers");
}
"""

DRIVER = r"""
.text
.global host_entry
host_entry:
    // A synthetic long-mode CPU frame, followed by the stub's error/function.
    subq $40, %rsp
    pushq $0
    pushq %rdi
    jmp Err_Code

.global host_invoke
host_invoke:
    pushq %r12
    pushq %r13
    pushq %r14
    subq $512, %rsp
    fxsave64 (%rsp)
    movq %rsi, %r13
    movq %rdx, %r14
    fxrstor64 (%rdi)
    movq %r14, %rdi
    call host_entry
    fxsave64 (%r13)
    fxrstor64 (%rsp)
    addq $512, %rsp
    popq %r14
    popq %r13
    popq %r12
    retq

.global host_sse_clobber
host_sse_clobber:
    movq %rsp, %rax
    andq $15, %rax
    cmpq $8, %rax
    jne bad_alignment
    fninit
    ldmxcsr clean_mxcsr(%rip)
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
        pxor %xmm\n, %xmm\n
    .endr
    retq
bad_alignment:
    ud2
.section .rodata
.align 4
clean_mxcsr:
    .long 0x1f80
.section .note.GNU-stack,"",@progbits
"""


@unittest.skipUnless(platform.machine() in ("x86_64", "AMD64"), "x86_64 entry assembly")
class FpuEntryTests(unittest.TestCase):
    def test_nested_common_entry_preserves_live_fpu_state(self):
        source = (ROOT / "OpenXJ380/kernel/intr/handler.S").read_text()
        common = source[:source.index("// 0 #DE")]
        # Keep the save/call/restore body intact; only emulate privilege changes
        # and consume the synthetic hardware frame in place of IRET.
        common = re.sub(r"(?m)^\s*cli\s*$", "    nop", common)
        common = re.sub(r"(?m)^\s*movq\s+%(?:rax|rdi),\s*%(?:ds|es)\s*$", "    nop", common)
        common = common.replace("    iretq", "    addq $40, %rsp\n    retq")
        with tempfile.TemporaryDirectory(prefix="xj380-fpu-entry-") as directory:
            work = Path(directory)
            (work / "entry.S").write_text(common + DRIVER)
            (work / "harness.cpp").write_text(HARNESS)
            binary = work / "entry"
            subprocess.run(["clang++", "-std=c++17", "-O2", "-g", "-mno-red-zone",
                            "-Wall", "-Wextra", "-Werror", "-iquote", str(ROOT / "OpenXJ380/kernel/intr"),
                            str(work / "harness.cpp"),
                            str(work / "entry.S"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
