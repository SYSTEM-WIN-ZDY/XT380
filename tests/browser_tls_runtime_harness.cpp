#include "../user/browser/browser_tls_runtime.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

static unsigned char *storage, *payload;
static size_t requested;
static uintptr_t current_fs = 0x12340000;
static unsigned allocations, frees;
static bool allocation_failure, fs_failure;

static void *allocate(size_t size)
{
    ++allocations;
    if (allocation_failure) return nullptr;
    requested = size;
    storage = static_cast<unsigned char *>(std::malloc(size + 64));
    assert(storage);
    std::memset(storage, 0xa5, size + 64);
    payload = storage + 19; // Deliberately misalign the allocator's result.
    return payload;
}

static void deallocate(void *memory)
{
    assert(memory == payload && current_fs == 0x12340000);
    for (size_t index = 0; index < 19; ++index) assert(storage[index] == 0xa5);
    for (size_t index = requested + 19; index < requested + 64; ++index) assert(storage[index] == 0xa5);
    ++frees;
    std::free(storage);
    storage = payload = nullptr;
}

static uintptr_t read_fs() { return current_fs; }

static bool write_fs(uintptr_t value)
{
    if (fs_failure) return false;
    current_fs = value;
    return true;
}

int main()
{
    const BrowserTlsHooks hooks {allocate, deallocate, read_fs, write_fs};
    const unsigned char initial[] {17, 29, 43, 71, 97, 113, 131};
    const BrowserTlsImage images[] {{nullptr, 0, 40, 8}, {initial, sizeof(initial), 73, 64},
                                   {initial, sizeof(initial), 193, 128}, {nullptr, 0, 0, 1}};
    for (const auto &image : images)
    {
        BrowserTlsRuntime runtime;
        assert(browser_tls_prepare(image, hooks, 0xabcdef1234567890ULL, runtime));
        const size_t span = (image.memory_size + image.alignment - 1) & ~(image.alignment - 1);
        const auto pointer = runtime.thread_pointer;
        const auto *data = reinterpret_cast<const unsigned char *>(pointer - span);
        assert(pointer % (image.alignment < 16 ? 16 : image.alignment) == 0);
        assert(reinterpret_cast<uintptr_t>(data) % image.alignment == 0);
        assert(reinterpret_cast<uintptr_t>(data) >= reinterpret_cast<uintptr_t>(payload));
        for (size_t index = 0; index < span; ++index)
            assert(data[index] == (index < image.file_size ? initial[index] : 0));
        assert(*reinterpret_cast<const uintptr_t *>(pointer) == pointer && current_fs == pointer);
        assert(*reinterpret_cast<const uintptr_t *>(pointer + 0x28) == 0xabcdef1234567890ULL);
        assert(runtime.previous_fs == 0x12340000 && runtime.allocation == payload);
        const unsigned before = allocations;
        assert(!browser_tls_prepare(image, hooks, 0, runtime) && allocations == before);
        fs_failure = true;
        const unsigned before_free = frees;
        assert(!browser_tls_restore(hooks, runtime));
        assert(runtime.allocation == payload && frees == before_free);
        fs_failure = false;
        assert(browser_tls_restore(hooks, runtime));
        assert(!runtime.allocation && !runtime.thread_pointer && current_fs == 0x12340000);
        assert(browser_tls_restore(hooks, runtime));
    }
    BrowserTlsRuntime runtime;
    const unsigned before = allocations;
    for (const BrowserTlsImage invalid : {BrowserTlsImage {nullptr, 0, 1, 3},
        BrowserTlsImage {nullptr, 2, 1, 8}, BrowserTlsImage {nullptr, 1, 1, 8},
        BrowserTlsImage {nullptr, 0, static_cast<size_t>(-1), 8}})
        assert(!browser_tls_prepare(invalid, hooks, 0, runtime));
    assert(allocations == before);
    allocation_failure = true;
    assert(!browser_tls_prepare(images[0], hooks, 0, runtime) && !runtime.allocation);
    allocation_failure = false;
    fs_failure = true;
    const unsigned before_free = frees;
    assert(!browser_tls_prepare(images[0], hooks, 0, runtime) && !runtime.allocation);
    assert(frees == before_free + 1);
    fs_failure = false;
    std::puts("TLS image bounds, zero fill, alignment, TCB, restore and failure cleanup PASS");
}
