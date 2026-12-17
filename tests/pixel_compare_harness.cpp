#include <graphics/pixel_compare.h>
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>
extern "C" bool old_equal(const void *, const void *, uint64_t);
extern "C" bool new_equal(const void *, const void *, uint64_t);

static void check()
{
    assert(gpu::equal_pixel_bytes(nullptr, nullptr, 0));
    for (unsigned a = 0; a < 32; ++a)
        for (unsigned b = 0; b < 32; ++b)
            for (unsigned n = 0; n < 129; ++n)
            {
                std::vector<unsigned char> left(n + a), right(n + b);
                for (unsigned i = 0; i < n; ++i) left[a + i] = right[b + i] = (i * 19) ^ 0xa7;
                assert(new_equal(left.data() + a, right.data() + b, n));
                for (unsigned i = 0; i < n; ++i)
                {
                    right[b + i] ^= 0x80;
                    assert(!new_equal(left.data() + a, right.data() + b, n));
                    right[b + i] ^= 0x80;
                }
            }
    const size_t page = size_t(sysconf(_SC_PAGESIZE));
    auto *a = static_cast<unsigned char *>(mmap(nullptr, page * 2, PROT_READ | PROT_WRITE,
                                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    auto *b = static_cast<unsigned char *>(mmap(nullptr, page * 2, PROT_READ | PROT_WRITE,
                                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(a != MAP_FAILED && b != MAP_FAILED);
    assert(mprotect(a + page, page, PROT_NONE) == 0 && mprotect(b + page, page, PROT_NONE) == 0);
    std::memset(a, 0xa5, page);
    std::memset(b, 0xa5, page);
    for (size_t n = 0; n <= page; ++n)
    {
        assert(new_equal(a + page - n, b + page - n, n));
        if (!n) continue;
        b[page - 1] ^= 1;
        assert(!new_equal(a + page - n, b + page - n, n));
        b[page - 1] ^= 1;
    }
    assert(munmap(a, page * 2) == 0 && munmap(b, page * 2) == 0);
    puts("PASS snapshot equality: all offsets/tails/mismatch positions, protected ends, no padding reads");
}

static void benchmark()
{
    constexpr size_t row = 1920 * 4, rows = 1080, repeats = 64;
    std::vector<unsigned char> a(row * rows + 1, 0xa5), b = a;
    using Fn = bool (*)(const void *, const void *, uint64_t);
    std::vector<long long> old_times, new_times;
    for (unsigned trial = 0; trial < 5; ++trial)
        for (unsigned turn = 0; turn < 2; ++turn)
        {
            const bool old = (turn ^ (trial & 1)) == 0;
            Fn compare = old ? old_equal : new_equal;
            const auto began = std::chrono::steady_clock::now();
            size_t equals = 0;
            for (size_t pass = 0; pass < repeats; ++pass)
            {
                __asm__ volatile("" : : "r"(a.data()), "r"(b.data()) : "memory");
                for (size_t y = 0; y < rows; ++y)
                    equals += compare(a.data() + 1 + y * row, b.data() + 1 + y * row, row);
            }
            assert(equals == repeats * rows);
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - began).count();
            (old ? old_times : new_times).push_back(ns);
        }
    std::sort(old_times.begin(), old_times.end());
    std::sort(new_times.begin(), new_times.end());
    std::printf("PIXEL_COMPARE_MODEL bytes=%zu repeats=%zu old_median_ns=%lld new_median_ns=%lld ratio=%.4f\n",
                row * rows, repeats, old_times[2], new_times[2], double(new_times[2]) / old_times[2]);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !std::strcmp(argv[1], "--bench")) benchmark();
    else check();
}
