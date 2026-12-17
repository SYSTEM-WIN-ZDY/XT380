// SPDX-License-Identifier: Apache-2.0
// Host-side SDL2 hook for QEMU's offscreen GL scanout. QMP's CPU surface can
// disappear once VirGL begins presenting. Read only explicitly requested frames.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// The QEMU host needs only the SDL2 runtime, including for this diagnostic.
extern void *SDL_GL_GetProcAddress(const char *);
extern void SDL_GL_GetDrawableSize(void *, int *, int *);
extern uint32_t SDL_GetWindowID(void *);
static uint32_t window_id;

static void capture_frame(void *window)
{
    int width, height;
    SDL_GL_GetDrawableSize(window, &width, &height);
    if (width <= 0 || height <= 0 || width > 8192 || height > 8192) return;

    void (*get)(unsigned, int *) = SDL_GL_GetProcAddress("glGetIntegerv");
    void (*store)(unsigned, int) = SDL_GL_GetProcAddress("glPixelStorei");
    void (*bind_frame)(unsigned, unsigned) = SDL_GL_GetProcAddress("glBindFramebuffer");
    void (*bind_buffer)(unsigned, unsigned) = SDL_GL_GetProcAddress("glBindBuffer");
    void (*read_pixels)(int, int, int, int, unsigned, unsigned, void *) = SDL_GL_GetProcAddress("glReadPixels");
    if (!get || !store || !bind_frame || !bind_buffer || !read_pixels) return;
    size_t stride = (size_t)width * 3;
    unsigned char *pixels = calloc(height, stride);
    if (!pixels) return;

    // Preserve QEMU's framebuffer, PBO, and pixel pack layout across readback.
    enum
    {
        READ_FRAMEBUFFER = 0x8ca8, READ_FRAMEBUFFER_BINDING = 0x8caa,
        PACK_BUFFER = 0x88eb, PACK_BUFFER_BINDING = 0x88ed,
        PACK_ROW_LENGTH = 0x0d02, PACK_SKIP_ROWS = 0x0d03, PACK_SKIP_PIXELS = 0x0d04, PACK_ALIGNMENT = 0x0d05,
        RGB = 0x1907, UNSIGNED_BYTE = 0x1401
    };
    int framebuffer, buffer, previous[4];
    const unsigned layout[] = {PACK_ROW_LENGTH, PACK_SKIP_ROWS, PACK_SKIP_PIXELS, PACK_ALIGNMENT};
    get(READ_FRAMEBUFFER_BINDING, &framebuffer);
    get(PACK_BUFFER_BINDING, &buffer);
    bind_frame(READ_FRAMEBUFFER, 0);
    bind_buffer(PACK_BUFFER, 0);
    for (int i = 0; i < 4; ++i)
    {
        get(layout[i], &previous[i]);
        store(layout[i], layout[i] == PACK_ALIGNMENT);
    }
    read_pixels(0, 0, width, height, RGB, UNSIGNED_BYTE, pixels);
    for (int i = 0; i < 4; ++i) store(layout[i], previous[i]);
    bind_buffer(PACK_BUFFER, buffer);
    bind_frame(READ_FRAMEBUFFER, framebuffer);

    FILE *file = fopen("capture.part", "wbx");
    if (file)
    {
        int ok = fprintf(file, "P6\n%d %d\n255\n", width, height) > 0;
        for (int row = height - 1; row >= 0 && ok; --row)
            ok = fwrite(pixels + stride * row, 1, stride, file) == stride;
        if (fclose(file) == 0 && ok) rename("capture.part", "capture.ppm");
        else unlink("capture.part");
    }
    free(pixels);
}

void SDL_GL_SwapWindow(void *window)
{
    static void (*swap)(void *);
    if (!swap) swap = dlsym(RTLD_NEXT, "SDL_GL_SwapWindow");
    if (!window_id) window_id = SDL_GetWindowID(window);
    if (access("capture.request", F_OK) == 0 && unlink("capture.request") == 0) capture_frame(window);
    swap(window);
}

// Request one redraw of a stationary login/desktop without touching guest input.
int SDL_PollEvent(void *event)
{
    static int (*poll)(void *);
    if (!poll) poll = dlsym(RTLD_NEXT, "SDL_PollEvent");
    int result = poll(event);
    static int exposed;
    if (result || !event || !window_id) return result;
    if (access("capture.request", F_OK) != 0) exposed = 0;
    else if (!exposed)
    {
        // SDL2's SDL_WindowEvent prefix, SDL_WINDOWEVENT / SDL_WINDOWEVENT_EXPOSED.
        uint32_t fields[6] = {0x200, 0, window_id, 3, 0, 0};
        memcpy(event, fields, sizeof(fields));
        exposed = 1;
        return 1;
    }
    return 0;
}

// SDL2 offscreen keeps the first EGL pbuffer across logical window resizes.
// Reserve room for the desktop before the initial 640x480 firmware mode, or
// glReadPixels after a mode change returns only the lower-left 640x480 crop.
extern void SDL_SetWindowSize(void *, int, int);
void *SDL_CreateWindow(const char *title, int x, int y, int width, int height, uint32_t flags)
{
    void *(*create)(const char *, int, int, int, int, uint32_t) = dlsym(RTLD_NEXT, "SDL_CreateWindow");
    int w = width < 1920 ? 1920 : width, h = height < 1080 ? 1080 : height;
    void *window = create(title, x, y, w, h, flags);
    if (window && (w != width || h != height)) SDL_SetWindowSize(window, width, height);
    return window;
}
