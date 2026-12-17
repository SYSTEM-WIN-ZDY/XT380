#include "../user/browser/browser_tls_runtime.h"

// No hosted CRT or libc participates: these are real local-exec ELF TLS
// relocations, initialized by the same helper used by browser_start.cpp.
#ifdef TEST_TLS_DATA
alignas(64) thread_local volatile uint64_t initialized_tls = 0x123456789abcdef0ULL;
#endif
#ifdef TEST_TLS_ZERO
alignas(128) thread_local volatile unsigned char zero_tls[193];
#endif

extern "C" const BrowserTlsImage __browser_tls_image;
alignas(128) static unsigned char arena[8192];
static size_t requested;
static uintptr_t previous;
static bool freed;

static long system_call(long number, long first = 0, long second = 0)
{
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(number), "D"(first), "S"(second)
                     : "rcx", "r11", "memory");
    return result;
}

[[noreturn]] static void fail(int code)
{
    system_call(60, code);
    for (;;) {}
}

static uintptr_t read_fs()
{
    uintptr_t result = 0;
    if (system_call(158, 0x1003, reinterpret_cast<long>(&result))) fail(1);
    return result;
}

static bool write_fs(uintptr_t value) { return system_call(158, 0x1002, value) == 0; }

static void *allocate(size_t bytes)
{
    if (bytes > sizeof(arena) - 32) return nullptr;
    requested = bytes;
    for (auto &byte : arena) byte = 0xa5;
    return arena + 19;
}

static void deallocate(void *block)
{
    if (block != arena + 19 || read_fs() != previous) fail(2);
    for (size_t index = 0; index < 19; ++index) if (arena[index] != 0xa5) fail(3);
    for (size_t index = requested + 19; index < sizeof(arena); ++index) if (arena[index] != 0xa5) fail(4);
    freed = true;
}

__attribute__((noinline)) static void check_tls(uintptr_t pointer)
{
    uintptr_t self, guard;
    __asm__ volatile("movq %%fs:0, %0; movq %%fs:0x28, %1" : "=r"(self), "=r"(guard));
    if (self != pointer || pointer % 16 || guard != 0xfedcba9876543210ULL) fail(5);
#ifdef TEST_TLS_DATA
    if (initialized_tls != 0x123456789abcdef0ULL || reinterpret_cast<uintptr_t>(&initialized_tls) % 64) fail(6);
    if (reinterpret_cast<uintptr_t>(&initialized_tls) < reinterpret_cast<uintptr_t>(arena + 19) ||
        reinterpret_cast<uintptr_t>(&initialized_tls) >= pointer) fail(7);
    initialized_tls = 0x3141592653589793ULL;
    if (initialized_tls != 0x3141592653589793ULL) fail(8);
#endif
#ifdef TEST_TLS_ZERO
    if (reinterpret_cast<uintptr_t>(&zero_tls) % 128) fail(9);
    for (size_t index = 0; index < sizeof(zero_tls); ++index) if (zero_tls[index]) fail(10);
    if (reinterpret_cast<uintptr_t>(&zero_tls) < reinterpret_cast<uintptr_t>(arena + 19) ||
        reinterpret_cast<uintptr_t>(&zero_tls) + sizeof(zero_tls) > pointer) fail(11);
    zero_tls[192] = 77;
    if (zero_tls[192] != 77) fail(12);
#endif
}

// A kernel jumps to the ELF entry point without a C caller's return address.
// Match browser_start.cpp's explicit stack realignment before optimized code.
#ifdef TEST_PRODUCTION_STARTUP
extern "C" void xapi_start(int, char **, char **);
extern "C" {
char **environ;
uintptr_t __stack_chk_guard = 0xfedcba9876543210ULL;
void *malloc(size_t size) { return allocate(size); }
void free(void *block) { deallocate(block); }
void xapi_OutputSerial(char *) {}
void __register_frame(const void *) {}
void __deregister_frame(const void *) {}
uint64_t enter_syscall(uint64_t number, uint64_t first, uint64_t second, uint64_t, uint64_t, uint64_t, uint64_t)
{
    if (number != 158) fail(15);
    if (first == 0x1003) return read_fs(); // XJ380 returns FS directly.
    if (first == 0x1002) return write_fs(second) ? 0 : static_cast<uint64_t>(-1);
    fail(16);
}
[[noreturn]] void exit(int code)
{
    if (code || !freed || read_fs() != previous) fail(17);
    system_call(60, 0);
    for (;;) {}
}
}

extern "C" int browser_test_main(int, char **, char **) asm("_Z4mainiPPcS0_");
extern "C" int browser_test_main(int, char **, char **)
{
    check_tls(read_fs());
    return 0;
}
#endif

extern "C" [[noreturn]] __attribute__((force_align_arg_pointer)) void _start()
{
#ifdef TEST_PRODUCTION_STARTUP
    previous = read_fs();
    xapi_start(0, nullptr, nullptr);
    fail(18);
#else
    const BrowserTlsImage image = __browser_tls_image;
    const BrowserTlsHooks hooks {allocate, deallocate, read_fs, write_fs};
    BrowserTlsRuntime runtime;
    previous = read_fs();
    if (!browser_tls_prepare(image, hooks, 0xfedcba9876543210ULL, runtime)) fail(13);
    check_tls(runtime.thread_pointer);
    if (!browser_tls_restore(hooks, runtime) || !freed || read_fs() != previous || runtime.allocation) fail(14);
    system_call(60, 0);
    for (;;) {}
#endif
}
