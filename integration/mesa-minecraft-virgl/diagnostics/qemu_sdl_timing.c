// SPDX-License-Identifier: Apache-2.0
// Optional host-only LD_PRELOAD probe for QEMU's SDL2 OpenGL display.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// SDL exposes the window as an opaque handle. Resolve through the loaded SDL
// library because QEMU can open its display modules with local symbol scope.
typedef struct SDL_Window SDL_Window;
static void (*swap_window)(SDL_Window *);
static int (*make_current)(SDL_Window *, void *);
static int (*set_swap_interval)(int);
static pthread_once_t resolved = PTHREAD_ONCE_INIT;

enum phase { make, swap, interval };
// Long HMCL sessions can contain hundreds of thousands of MakeCurrent calls.
// Keep the small default for short probes and avoid allocation on the GL path.
#ifndef XJ380_SDL_SAMPLE_LIMIT
#define XJ380_SDL_SAMPLE_LIMIT 16384
#endif
enum { sample_limit = XJ380_SDL_SAMPLE_LIMIT };
struct sample
{
    uint64_t realtime_ns, duration_ns;
    enum phase phase;
    int argument, result;
};
static struct sample samples[sample_limit];
static _Atomic unsigned char recorded[sample_limit];
static _Atomic unsigned used;
static const char *output;
static pid_t owner;

__attribute__((constructor)) static void init(void)
{
    const char *path = getenv("XJ380_QEMU_SDL_TIMING");
    if (!path || !*path) return;
    char executable[4096];
    const ssize_t size = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    if (size < 0 || (size_t)size == sizeof(executable) - 1) return;
    executable[size] = '\0';
    const char *name = strrchr(executable, '/');
    if (!name || strcmp(name + 1, "qemu-system-x86_64")) return;
    // Helpers can inherit the preload, either across a fork or on exec.
    // Only the selected QEMU process may create the result file.
    owner = getpid();
    output = path;
}

static void resolve(void)
{
    void *sdl = dlopen("libSDL2-2.0.so.0", RTLD_LAZY | RTLD_NOLOAD);
    if (sdl)
    {
        swap_window = dlsym(sdl, "SDL_GL_SwapWindow");
        make_current = dlsym(sdl, "SDL_GL_MakeCurrent");
        set_swap_interval = dlsym(sdl, "SDL_GL_SetSwapInterval");
        dlclose(sdl);
    }
    if (!swap_window || !make_current || !set_swap_interval)
        abort();
}

static uint64_t now_ns(clockid_t clock)
{
    struct timespec value;
    if (clock_gettime(clock, &value)) return 0;
    return (uint64_t)value.tv_sec * UINT64_C(1000000000) + (uint64_t)value.tv_nsec;
}

static struct sample begin(enum phase phase, int argument)
{
    return (struct sample){output ? now_ns(CLOCK_REALTIME) : 0,
                           output ? now_ns(CLOCK_MONOTONIC) : 0, phase, argument, 0};
}

static void finish(struct sample value, int result)
{
    if (!value.realtime_ns || !value.duration_ns) return;
    const uint64_t end = now_ns(CLOCK_MONOTONIC);
    if (end < value.duration_ns) return;
    const unsigned slot = atomic_fetch_add_explicit(&used, 1, memory_order_relaxed);
    if (slot >= sample_limit) return;
    value.duration_ns = end - value.duration_ns;
    value.result = result;
    samples[slot] = value;
    atomic_store_explicit(&recorded[slot], 1, memory_order_release);
}

int SDL_GL_MakeCurrent(SDL_Window *window, void *context)
{
    const int saved = errno;
    pthread_once(&resolved, resolve);
    const struct sample sample = begin(make, 0);
    errno = saved;
    const int result = make_current(window, context);
    const int after = errno;
    finish(sample, result);
    errno = after;
    return result;
}

void SDL_GL_SwapWindow(SDL_Window *window)
{
    const int saved = errno;
    pthread_once(&resolved, resolve);
    const struct sample sample = begin(swap, 0);
    errno = saved;
    swap_window(window);
    const int after = errno;
    finish(sample, 0);
    errno = after;
}

int SDL_GL_SetSwapInterval(int interval_value)
{
    const int saved = errno;
    pthread_once(&resolved, resolve);
    const struct sample sample = begin(interval, interval_value);
    errno = saved;
    const int result = set_swap_interval(interval_value);
    const int after = errno;
    finish(sample, result);
    errno = after;
    return result;
}

__attribute__((destructor)) static void dump(void)
{
    if (!output || owner != getpid()) return;
    const unsigned attempted = atomic_load_explicit(&used, memory_order_relaxed);
    if (!attempted) return;
    FILE *file = fopen(output, "wx");
    if (!file) return;
    fprintf(file, "SDL_TIMING_V1 pid=%ld attempted=%u\n", (long)owner, attempted);
    fputs("phase,realtime_ns,duration_ns,argument,result\n", file);
    for (unsigned index = 0; index < attempted && index < sample_limit; ++index)
    {
        if (!atomic_load_explicit(&recorded[index], memory_order_acquire)) continue;
        const struct sample *s = &samples[index];
        const char *names[] = {"make_current", "swap_window", "set_swap_interval"};
        fprintf(file, "%s,%" PRIu64 ",%" PRIu64 ",%d,%d\n",
                names[s->phase], s->realtime_ns, s->duration_ns, s->argument, s->result);
    }
    fclose(file);
}
