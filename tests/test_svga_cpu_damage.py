"""Exercise VMware CPU scanout damage handling from the production method."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SvgaCpuDamageTests(unittest.TestCase):
    def test_damage_sparse_stores_and_failed_update_retry(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")

        source = (ROOT / "kmod/gpu/svga/vmware_svga.cpp").read_text()
        helper_start = source.index("uint32_t bgra(")
        helper_end = source.index("\n} // namespace", helper_start)
        helpers = source[helper_start:helper_end]
        method_start = source.index("G2DStatus VmwareSvga::present_cpu(")
        method_end = source.index("\nG2DStatus VmwareSvga::copy_primary(", method_start)
        method = source[method_start:method_end].replace(
            "VmwareSvga::present_cpu", "TestVmwareSvga::present_cpu", 1
        )

        harness = r"""#include <svga/vmware_svga.h>
#include <display_patch.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace gpu {
""" + helpers + r"""
class TestVmwareSvga
{
  public:
    explicit TestVmwareSvga(uint32_t width, uint32_t height)
        : width_(width), height_(height), pitch_(width * sizeof(uint32_t)),
          vram_(reinterpret_cast<volatile uint8_t *>(calloc(width * height, sizeof(uint32_t))))
    {
        assert(vram_ != nullptr);
    }

    ~TestVmwareSvga()
    {
        free(cpu_shadow_);
        free(const_cast<uint8_t *>(vram_));
    }

    G2DStatus execute(const uint32_t *words, uint32_t count)
    {
        commands.assign(words, words + count);
        return execute_status;
    }

    uint32_t pixel(uint32_t x, uint32_t y) const
    {
        const auto *pixels = reinterpret_cast<volatile const uint32_t *>(vram_);
        return pixels[y * width_ + x];
    }

    std::vector<uint32_t> commands;
    G2DStatus execute_status{G2D_OK};
    bool healthy_{true};
    uint32_t width_{}, height_{}, pitch_{}, framebuffer_offset_{}, pending_fence_{};
    volatile uint8_t *vram_{};
    uint32_t *cpu_shadow_{};
    uint64_t cpu_shadow_bytes_{};
    bool cpu_shadow_valid_{};

    G2DStatus present_cpu(const G2DSurfaceView &source, const G2DRect *damage, const DisplayPatch *patch = nullptr);
};
""" + method + r"""
} // namespace gpu

int main()
{
    constexpr uint32_t width = 12, height = 8;
    std::vector<uint32_t> pixels(width * height, 0xff202020);
    pixels[2 * width + 4] = 0xffe01020; // Cursor before movement.
    G2DSurfaceView source{};
    source.desc = {width, height, uint64_t(width) * sizeof(uint32_t), G2D_BGRA8888, G2D_ALPHA_OPAQUE};
    source.pixels = pixels.data();
    source.bytes = pixels.size() * sizeof(uint32_t);
    source.access = G2D_ACCESS_READ;

    gpu::TestVmwareSvga display(width, height);
    assert(display.present_cpu(source, nullptr) == G2D_OK);
    assert((display.commands == std::vector<uint32_t>{1, 0, 0, width, height}));
    assert(display.pixel(4, 2) == 0xffe01020);

    // Move the cursor inside an interior damage rectangle whose right edge is
    // strictly before the screen edge. The old and new locations must both be
    // copied from the source into scanout and emitted as one bounded update.
    display.commands.clear();
    pixels[2 * width + 4] = 0xff202020;
    pixels[3 * width + 5] = 0xffe01020;
    const G2DRect cursor_damage{3, 1, 5, 4}; // x2=8 while width=12.
    assert(display.present_cpu(source, &cursor_damage) == G2D_OK);
    assert(display.pixel(4, 2) == 0xff202020);
    assert(display.pixel(5, 3) == 0xffe01020);
    assert(display.pixel(2, 2) == 0xff202020);
    assert((display.commands == std::vector<uint32_t>{1, 4, 2, 2, 2}));

    // A later isolated interior pixel also uses the scan rectangle's sentinel.
    display.commands.clear();
    pixels[6 * width + 7] = 0xff123456;
    const G2DRect interior_damage{6, 5, 3, 2}; // x2=9 while width=12.
    assert(display.present_cpu(source, &interior_damage) == G2D_OK);
    assert(display.pixel(7, 6) == 0xff123456);
    assert((display.commands == std::vector<uint32_t>{1, 7, 6, 1, 1}));

    // A panel over the CPU scene is sampled only at scanout. A newer CPU
    // pixel under it survives, and padded panel rows use their own pitch.
    uint32_t panel_pixels[]{0xff010203, 0xff040506, 0, 0xff070809, 0xff0a0b0c, 0};
    const gpu::DisplayPatch panel{{{2, 2, 12, G2D_BGRA8888, G2D_ALPHA_OPAQUE}, panel_pixels,
                                   sizeof(panel_pixels), G2D_ACCESS_READ}, 6, 4};
    const G2DRect panel_damage{6, 4, 2, 2};
    assert(display.present_cpu(source, &panel_damage, &panel) == G2D_OK);
    assert(display.pixel(6, 4) == panel_pixels[0] && display.pixel(7, 5) == panel_pixels[4]);
    pixels[5 * width + 7] = 0xffabcd55;
    assert(display.present_cpu(source, &panel_damage, &panel) == G2D_OK);
    assert(display.pixel(7, 5) == panel_pixels[4]);
    assert(display.present_cpu(source, &panel_damage) == G2D_OK);
    assert(display.pixel(7, 5) == 0xffabcd55 && display.pixel(7, 6) == 0xff123456);

    // Two changed endpoints still need one broad UPDATE, but the unchanged
    // middle must not be written to UC VRAM. A read-only page inside the fake
    // aperture turns an unnecessary store into a real protection fault.
    const size_t page = size_t(sysconf(_SC_PAGESIZE));
    assert(page >= 4096 && (page & (page - 1)) == 0);
    const uint32_t wide_width = uint32_t(3 * page / sizeof(uint32_t));
    std::vector<uint32_t> wide_pixels(wide_width, 0xff112233);
    for (uint32_t x = 0; x < wide_width; ++x) wide_pixels[x] ^= (x * 0x010305U) & 0x00ffffffU;
    G2DSurfaceView wide_source = source;
    wide_source.desc = {wide_width, 1, wide_width * sizeof(uint32_t), G2D_BGRA8888, G2D_ALPHA_OPAQUE};
    wide_source.pixels = wide_pixels.data();
    wide_source.bytes = wide_pixels.size() * sizeof(uint32_t);
    gpu::TestVmwareSvga wide(wide_width, 1);
    assert(wide.present_cpu(wide_source, nullptr) == G2D_OK);
    uintptr_t protected_page = ((reinterpret_cast<uintptr_t>(wide.vram_) + page - 1) & ~(page - 1)) + page;
    assert(protected_page > reinterpret_cast<uintptr_t>(wide.vram_));
    assert(protected_page + page < reinterpret_cast<uintptr_t>(wide.vram_) + wide_source.bytes);
    assert(mprotect(reinterpret_cast<void *>(protected_page), page, PROT_READ) == 0);
    wide_pixels.front() = 0xffaabbcc;
    wide_pixels.back() = 0xff778899;
    const G2DRect wide_damage{0, 0, wide_width, 1};
    assert(wide.present_cpu(wide_source, &wide_damage) == G2D_OK);
    assert((wide.commands == std::vector<uint32_t>{1, 0, 0, wide_width, 1}));
    assert(mprotect(reinterpret_cast<void *>(protected_page), page, PROT_READ | PROT_WRITE) == 0);
    for (uint32_t x = 0; x < wide_width; ++x) assert(wide.pixel(x, 0) == wide_pixels[x]);
    wide.commands.clear();
    assert(wide.present_cpu(wide_source, &wide_damage) == G2D_OK && wide.commands.empty());

    // Dense changed runs terminate immediately before the protected page.
    // Vary their length so every destination alignment, 16-byte store, 64-byte
    // group and short tail is exercised without writing one unchanged pixel.
    const uint32_t protected_x = uint32_t((protected_page - reinterpret_cast<uintptr_t>(wide.vram_)) / 4);
    assert(mprotect(reinterpret_cast<void *>(protected_page), page, PROT_READ) == 0);
    for (uint32_t length = 1; length <= 79; ++length)
    {
        const uint32_t first = protected_x - length;
        for (uint32_t x = first; x < protected_x; ++x) wide_pixels[x] ^= 0x00ffffff;
        const G2DRect run{int32_t(first), 0, length, 1};
        wide.commands.clear();
        assert(wide.present_cpu(wide_source, &run) == G2D_OK);
        assert((wide.commands == std::vector<uint32_t>{1, first, 0, length, 1}));
        for (uint32_t x = first; x < protected_x; ++x) assert(wide.pixel(x, 0) == wide_pixels[x]);
    }
    assert(mprotect(reinterpret_cast<void *>(protected_page), page, PROT_READ | PROT_WRITE) == 0);

    // A failed UPDATE invalidates the shadow. Even a later small damage must
    // rebuild the entire aperture, including an otherwise unchanged middle.
    wide.execute_status = G2D_DEVICE_LOST;
    wide_pixels.front() = 0xff010203;
    assert(wide.present_cpu(wide_source, &wide_damage) == G2D_DEVICE_LOST);
    assert(!wide.cpu_shadow_valid_);
    reinterpret_cast<volatile uint32_t *>(wide.vram_)[wide_width / 2] = 0;
    wide.execute_status = G2D_OK;
    const G2DRect small_retry{0, 0, 1, 1};
    assert(wide.present_cpu(wide_source, &small_retry) == G2D_OK);
    assert((wide.commands == std::vector<uint32_t>{1, 0, 0, wide_width, 1}));
    for (uint32_t x = 0; x < wide_width; ++x) assert(wide.pixel(x, 0) == wide_pixels[x]);

    // RGBA input is converted into the opaque BGRA shadow before bulk stores.
    // Alpha-only changes do not change the primary display's visible pixels.
    wide_source.desc.format = G2D_RGBA8888;
    for (uint32_t &pixel : wide_pixels) pixel = 0x803355aa;
    assert(wide.present_cpu(wide_source, nullptr) == G2D_OK);
    for (uint32_t x = 0; x < wide_width; ++x) assert(wide.pixel(x, 0) == 0xffaa5533);
    wide_pixels[1] = 0x003355aa;
    const G2DRect alpha_only{1, 0, 1, 1};
    wide.commands.clear();
    assert(wide.present_cpu(wide_source, &alpha_only) == G2D_OK && wide.commands.empty());

    std::puts("VMware CPU scanout: interior damage, sparse stores and failed-update retry PASS");
}
"""

        with tempfile.TemporaryDirectory(prefix="xj380-svga-cpu-damage-") as directory:
            work = Path(directory)
            (work / "cpu_damage.cpp").write_text(harness)
            binary = work / "cpu_damage"
            subprocess.run(
                [compiler, "-std=gnu++17", "-O1", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                 "-I", str(ROOT / "kmod/gpu"), "-idirafter", str(ROOT / "include"),
                 str(work / "cpu_damage.cpp"), "-o", str(binary)],
                check=True, timeout=30,
            )
            environment = os.environ.copy()
            environment["ASAN_OPTIONS"] = "detect_leaks=1"
            environment["UBSAN_OPTIONS"] = "halt_on_error=1"
            subprocess.run([str(binary)], check=True, timeout=10, env=environment)


if __name__ == "__main__":
    unittest.main()
