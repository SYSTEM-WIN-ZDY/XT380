// SPDX-License-Identifier: Apache-2.0
// Execute production retry wrappers with the actual project allocator archive.
#include <stddef.h>
#include <stdint.h>

extern "C" bool heap_init(uint8_t *, size_t);
extern "C" bool heap_extend(uint8_t *, size_t);
extern "C" void *malloc(size_t);
extern "C" void *realloc(void *, size_t);
extern "C" void *aligned_alloc(size_t, size_t);
extern "C" void free(void *);

extern "C" void *memset(void *ptr, int value, size_t count)
{
    auto *bytes = static_cast<unsigned char *>(ptr);
    for (size_t i = 0; i < count; ++i) bytes[i] = static_cast<unsigned char>(value);
    return ptr;
}

extern "C" void *memcpy(void *out, const void *input, size_t count)
{
    auto *dst = static_cast<unsigned char *>(out);
    auto *src = static_cast<const unsigned char *>(input);
    for (size_t i = 0; i < count; ++i) dst[i] = src[i];
    return out;
}

extern "C" void *memmove(void *out, const void *input, size_t count)
{
    auto *dst = static_cast<unsigned char *>(out);
    auto *src = static_cast<const unsigned char *>(input);
    if (dst < src) return memcpy(out, input, count);
    for (size_t i = count; i; --i) dst[i - 1] = src[i - 1];
    return out;
}

static long syscall6(long number, long a, long b, long c, long d, long e, long f)
{
    register long fourth __asm__("r10") = d;
    register long fifth __asm__("r8") = e;
    register long sixth __asm__("r9") = f;
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(number), "D"(a), "S"(b), "d"(c),
                     "r"(fourth), "r"(fifth), "r"(sixth) : "rcx", "r11", "memory");
    return result;
}

static int report(const char *text, int status)
{
    size_t size = 0;
    while (text[size]) ++size;
    syscall6(1, 1, reinterpret_cast<long>(text), size, 0, 0, 0);
    return status;
}

static unsigned irq_depth, extensions;
static uint8_t *arena;
static size_t mapped;
#define ALIGNED_BASE 4096
constexpr size_t CHUNK = 64 * 1024 * 1024, CAPACITY = 256 * 1024 * 1024;

static void require(bool condition)
{
    if (condition) return;
    report("HEAP_RETRY_FAIL\n", 1);
    syscall6(60, 1, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static uint64_t allocator_irq_save() { require(irq_depth++ == 0); return 0x202; }
static void allocator_irq_restore(uint64_t flags) { require(flags == 0x202 && irq_depth-- == 1); }
static bool kernel_heap_ready() { return true; }

static bool kernel_heap_extend(size_t size)
{
    require(irq_depth == 1);
    ++extensions;
    if (size > SIZE_MAX - 4095) return false;
    size = (size + 4095) & ~size_t(4095);
    if (size < CHUNK) size = CHUNK;
    if (size > CAPACITY - mapped) return false;
    bool result = heap_extend(arena + mapped, size);
    if (result) mapped += size;
    return result;
}

extern "C" void *__real_malloc(size_t size) { require(irq_depth == 1); return malloc(size); }
extern "C" void *__real_realloc(void *ptr, size_t size) { require(irq_depth == 1); return realloc(ptr, size); }
extern "C" void *__real_aligned_alloc(size_t alignment, size_t size)
{
    require(irq_depth == 1);
    return aligned_alloc(alignment, size);
}
extern "C" void __real_free(void *ptr) { require(irq_depth == 1); free(ptr); }

#include "production.inc"

extern "C" int heap_main(uint64_t *stack)
{
    require(stack[0] == 2);
    char mode = reinterpret_cast<char **>(stack + 1)[1][0];
    arena = reinterpret_cast<uint8_t *>(syscall6(9, 0, CAPACITY, 3, 0x22, -1, 0));
    require(reinterpret_cast<uintptr_t>(arena) < uintptr_t(-4095));
    mapped = 1024 * 1024;
    require(heap_init(arena, mapped));
    void *ptr = nullptr;
    if (mode == 'm') ptr = __wrap_malloc(CHUNK);
    else if (mode == 'r')
    {
        auto *small = static_cast<uint8_t *>(__wrap_malloc(64));
        require(small != nullptr);
        for (unsigned i = 0; i < 64; ++i) small[i] = uint8_t(i ^ 0x5a);
        ptr = __wrap_realloc(small, CHUNK);
        require(ptr != nullptr);
        for (unsigned i = 0; i < 64; ++i) require(static_cast<uint8_t *>(ptr)[i] == uint8_t(i ^ 0x5a));
    }
    else if (mode == 'a')
    {
        ptr = __wrap_aligned_alloc(64, CHUNK);
        require((reinterpret_cast<uintptr_t>(ptr) & 63) == 0);
    }
    else if (mode == 'o')
    {
        require(!extend_heap_for_allocation(SIZE_MAX - 1024));
        require(extensions == 0 && irq_depth == 0);
        return report("HEAP_RETRY_PASS overflow\n", 0);
    }
    require(ptr != nullptr && extensions == 1 && irq_depth == 0);
    auto *bytes = static_cast<uint8_t *>(ptr);
    bytes[0] = 42;
    bytes[CHUNK - 1] = 77;
    require(bytes[0] == 42 && bytes[CHUNK - 1] == 77);
    __wrap_free(ptr);
    require(irq_depth == 0);
    return report("HEAP_RETRY_PASS payload and allocator metadata\n", 0);
}

__asm__(".global _start\n_start:\nmov %rsp,%rdi\nand $-16,%rsp\ncall heap_main\nmov %eax,%edi\nmov $60,%eax\nsyscall\nud2\n");
