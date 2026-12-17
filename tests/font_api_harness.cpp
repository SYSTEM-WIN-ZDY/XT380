#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>
#define STB_TRUETYPE_IMPLEMENTATION
#include "../font/ttf/stb_ttf.h"
#undef STB_TRUETYPE_IMPLEMENTATION
#include <task/pcb.h>
#include <ttf.h>
using page_directory_t = void;
#include "../font/ttf/font_file.h"

thread_local unsigned             spin_depth;
static thread_local tcb_t         current_task;
stbtt_fontinfo                    font = {}, font_c = {};
static std::vector<unsigned char> files[4];
static std::atomic<unsigned>      loads, frees, live_buffers;
static std::atomic<int>           fail_role{-1}, blocked_role{-1};
static std::mutex                 load_mutex;
static std::condition_variable    load_condition;
static bool                       loader_entered, loader_continue;

tcb_t get_current_task()
{
    return current_task;
}
bool scheduler_is_enabled()
{
    return true;
}

int ttf_load_trusted_font(uint32_t role, TTFLoadedFont *loaded)
{
    assert(spin_depth == 0 && role < 4);
    ++loads;
    if (blocked_role == (int)role)
    {
        std::unique_lock<std::mutex> lock(load_mutex);
        loader_entered = true;
        load_condition.notify_all();
        load_condition.wait(lock, [] { return loader_continue; });
    }
    loaded->file_size = loaded->allocation_size = files[role].size();
    loaded->buffer                              = new char[loaded->allocation_size];
    ++live_buffers;
    std::memcpy(loaded->buffer, files[role].data(), loaded->file_size);
    if (fail_role == (int)role) return -12;
    assert(stbtt_InitFont(&loaded->info, (unsigned char *)loaded->buffer, 0));
    return 0;
}

void ttf_free_font_file(TTFLoadedFont *loaded)
{
    assert(spin_depth == 0);
    if (loaded->buffer)
    {
        assert(loaded->allocation_size);
        delete[] loaded->buffer;
        --live_buffers;
        ++frees;
    }
    *loaded = {};
}

SHEET_BUFFER LCD_AlphaBlend(SHEET_BUFFER fg, SHEET_BUFFER bg, uint8_t coverage)
{
    unsigned alpha = (unsigned(fg.a) * coverage + 127) / 255;
    bg.a           = alpha + (unsigned(bg.a) * (255 - alpha) + 127) / 255;
    return bg;
}

int chartorune(Rune *out, const char *text)
{
    unsigned char c = *text;
    if (c < 128)
    {
        *out = c;
        return 1;
    }
    int      length = c < 224 ? 2 : c < 240 ? 3 : 4;
    unsigned value  = c & (127 >> length);
    for (int n = 1; n < length; ++n)
    {
        if (!text[n] || (text[n] & 192) != 128)
        {
            *out = 0xfffd;
            return 1;
        }
        value = (value << 6) | (text[n] & 63);
    }
    *out = value;
    return length;
}

#include "../font/ttf/font_manager.cpp"
#include "../font/ttf/text_layout.cpp"

static void *write_fault;
static bool  header_race;
bool         user_range_mapped(void *, void *address, size_t bytes)
{
    return (uintptr_t)address >= 4096 && bytes <= UINTPTR_MAX - (uintptr_t)address;
}
bool copy_from_user_pagedir(void *image, void *destination, const void *source, size_t bytes)
{
    assert(spin_depth == 0);
    if (!user_range_mapped(image, (void *)source, bytes)) return false;
    std::memcpy(destination, source, bytes);
    if (header_race && bytes == 8)
    {
        ((uint32_t *)source)[1] = 99;
        header_race             = false;
    }
    return true;
}
bool copy_to_user_pagedir(void *image, void *destination, const void *source, size_t bytes)
{
    assert(spin_depth == 0);
    if (destination == write_fault || !user_range_mapped(image, destination, bytes)) return false;
    std::memcpy(destination, source, bytes);
    return true;
}

#include "../font/ttf/font_user.cpp"

static std::vector<SHEET_BUFFER> canvas(600 * 180);
static SHEET                     sheet = {canvas.data(), 600, 180};
static void                     *xapi_current_pagedir()
{
    return current_task->parent_group->pagedir;
}
static int xapi_copy_gui_string(char **out, uint64_t address)
{
    if (address < 4096) return -14;
    *out = strdup((const char *)address);
    return *out ? 0 : -12;
}
static int xapi_draw_text_request(XTextRequest *request, const char *text, XTextMetrics *metrics,
                                  const TTFFontFace *selected)
{
    return ttf_text_draw(&sheet, request, text, metrics, selected) ? 0 : -22;
}
#include "font_syscall.inc"

static XTextRequestV2 request(uint32_t operation, XTTF *out = nullptr)
{
    XTextRequestV2 value = {};
    value.base.size      = sizeof(value);
    value.base.version   = XTEXT_VERSION_SPECIFY;
    value.base.operation = operation;
    value.base.result    = (uint64_t)out;
    return value;
}

static int64_t load(const char *name, XTTF *out)
{
    auto value      = request(XTEXT_LOAD_FONT, out);
    value.base.text = (uint64_t)name;
    return do_xapi_TextLayout((uint64_t)&value);
}

static int64_t unload(XTTF *out)
{
    auto value = request(XTEXT_UNLOAD_FONT, out);
    return do_xapi_TextLayout((uint64_t)&value);
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    for (unsigned i = 0; i < 4; ++i)
    {
        std::ifstream input(argv[i + 1], std::ios::binary);
        assert(input.good());
        files[i] = std::vector<unsigned char>(std::istreambuf_iterator<char>(input), {});
    }
    assert(stbtt_InitFont(&font, files[0].data(), 0));
    assert(stbtt_InitFont(&font_c, files[1].data(), 0));
    process_control_block parent{(void *)0x1000}, child{(void *)0x2000}, stranger{(void *)0x3000};
    thread_control_block  main_task{&parent}, child_task{&child}, other_task{&stranger};
    current_task = &main_task;
    XTTF light = {}, bold = {}, another = {};
    assert(load("../XJ380L.ttf", &light) == -2 && light.handle == 0);
    assert(load("unknown.ttf", &light) == -2);
    assert(load("XJ380L.ttf", (XTTF *)1) == -14);
    fail_role = 2;
    assert(load("XJ380L.ttf", &light) == -12 && live_buffers == 0 && light.handle == 0);
    fail_role = -1;
    assert(load("XJ380L.ttf", &light) == 0 && light.font == XTEXT_FONT_LIGHT && live_buffers == 1);
    uint64_t original = light.handle;
    assert(load("XJ380B.ttf", &light) == -16 && light.handle == original);
    assert(load("XJ380L.ttf", &another) == 0 && another.handle != light.handle && live_buffers == 1);
    assert(load("XJ380B.ttf", &bold) == 0 && live_buffers == 2);

    TTFFontFace pinned = {};
    assert(ttf_font_acquire_specified(&parent, parent.pagedir, light.handle, &pinned) == 0);
    TTFFontFace active = {};
    assert(ttf_font_acquire_specified(&stranger, stranger.pagedir, light.handle, &active) == -9);
    assert(unload(&light) == 0 && !light.handle && !light.file_size && !light.version);
    assert(unload(&light) == 0 && live_buffers == 2);
    assert(unload(&another) == 0 && live_buffers == 2);
    XTextStyle   style = {XTEXT_FONT_SPECIFY, 16, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, 0, 0};
    XTextMetrics metrics;
    assert(ttf_text_metrics(&style, "H田 AV中", &metrics, &pinned));
    assert(metrics.advance_x > 0);
    ttf_font_release(&pinned);
    assert(live_buffers == 1);
    // A terminal thread may abandon a lease; quiescent process cleanup reclaims it too.
    assert(ttf_font_acquire_specified(&parent, parent.pagedir, bold.handle, &active) == 0);
    ttf_font_process_exit(&parent);
    assert(live_buffers == 0);
    assert(ttf_font_acquire_specified(&parent, parent.pagedir, original, &active) == -9);
    bold = {};

    // Different faces share one calibrated engine and retain distinct stroke coverage.
    unsigned coverage[2] = {};
    for (unsigned i = 0; i < 2; ++i)
    {
        XTTF selected = {};
        assert(load(i ? "XJ380B.ttf" : "XJ380L.ttf", &selected) == 0);
        auto draw        = request(XTEXT_DRAW);
        draw.font_handle = selected.handle;
        draw.base.style  = style;
        draw.base.text   = (uint64_t) "H田";
        draw.base.x      = 20;
        draw.base.y      = 20;
        draw.base.color  = 0xff000000;
        std::fill(canvas.begin(), canvas.end(), SHEET_BUFFER{});
        assert(do_xapi_TextLayout((uint64_t)&draw) == 0);
        for (auto pixel : canvas)
            coverage[i] += pixel.a;
        assert(unload(&selected) == 0 && live_buffers == 0);
    }
    assert(coverage[1] > coverage[0]);

    assert(load("XJ380L.ttf", &light) == 0);
    assert(ttf_font_process_fork(&parent, &child, child.pagedir) == 0);
    XTTF inherited = light;
    assert(unload(&light) == 0 && live_buffers == 1);
    current_task        = &child_task;
    auto measure        = request(XTEXT_MEASURE);
    measure.font_handle = inherited.handle;
    measure.base.style  = style;
    measure.base.text   = (uint64_t) "AV中";
    measure.base.result = (uint64_t)&metrics;
    assert(do_xapi_TextLayout((uint64_t)&measure) == 0 && metrics.advance_x > 0);
    current_task = &other_task;
    assert(do_xapi_TextLayout((uint64_t)&measure) == -9);
    current_task = &child_task;
    ttf_font_process_exec(&child, child.pagedir);
    assert(live_buffers == 0 && do_xapi_TextLayout((uint64_t)&measure) == -9);
    current_task = &main_task;

    // A failed output copy rolls back the handle reservation and its loaded data.
    write_fault = &light;
    assert(load("XJ380L.ttf", &light) == -14 && live_buffers == 0 && !light.handle);
    write_fault = nullptr;
    assert(load("XJ380L.ttf", &light) == 0 && unload(&light) == 0);

    // Two threads loading into one caller-owned object cannot lose a handle.
    blocked_role = 2;
    std::thread loading([&] {
        current_task = &main_task;
        assert(load("XJ380L.ttf", &light) == 0);
    });
    {
        std::unique_lock<std::mutex> lock(load_mutex);
        load_condition.wait(lock, [] { return loader_entered; });
    }
    assert(load("XJ380B.ttf", &light) == -16);
    {
        std::lock_guard<std::mutex> lock(load_mutex);
        loader_continue = true;
    }
    load_condition.notify_all();
    loading.join();
    blocked_role = -1;
    assert(unload(&light) == 0 && live_buffers == 0);

    // A version-1 request occupies exactly 96 bytes at the end of a mapped page.
    size_t page  = sysconf(_SC_PAGESIZE);
    char  *pages = (char *)mmap(nullptr, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(pages != MAP_FAILED && mprotect(pages + page, page, PROT_NONE) == 0);
    auto *old      = (XTextRequest *)(pages + page - sizeof(XTextRequest));
    *old           = {};
    old->size      = sizeof(*old);
    old->version   = XTEXT_VERSION;
    old->operation = XTEXT_MEASURE;
    old->style     = {XTEXT_FONT_UI, 12, 0, 0, 0, 0};
    old->text      = (uint64_t) "AV中";
    old->result    = (uint64_t)&metrics;
    assert(do_xapi_TextLayout((uint64_t)old) == 0 && metrics.advance_x > 0);
    header_race = true;
    assert(do_xapi_TextLayout((uint64_t)old) == -22);
    assert(munmap(pages, page * 2) == 0);

    for (unsigned i = 0; i < 12; ++i)
    {
        assert(load(i % 2 ? "XJ380L.ttf" : "XJ380B.ttf", &light) == 0);
        auto caret             = request(XTEXT_CARET);
        caret.font_handle      = light.handle;
        caret.base.style       = style;
        caret.base.text        = (uint64_t) "AV中文";
        caret.base.byte_offset = 1;
        caret.base.result      = (uint64_t)&metrics;
        assert(do_xapi_TextLayout((uint64_t)&caret) == 0 && metrics.advance_x > 0);
        caret.base.byte_offset = 3;
        assert(do_xapi_TextLayout((uint64_t)&caret) == -22);
        assert(unload(&light) == 0 && live_buffers == 0);
        assert(do_xapi_TextLayout((uint64_t)&caret) == -9);
    }
    // Exhaustion must reject a fork atomically, without leaving child references.
    XTTF full[1024] = {}, extra = {};
    for (unsigned i = 0; i < 1024; ++i)
        assert(ttf_font_load(&parent, parent.pagedir, (uint64_t)&full[i], "XJ380L.ttf", &full[i]) == 0);
    assert(live_buffers == 1);
    assert(ttf_font_load(&parent, parent.pagedir, (uint64_t)&extra, "XJ380L.ttf", &extra) == -23);
    assert(ttf_font_process_fork(&parent, &child, child.pagedir) == -23);
    assert(ttf_font_acquire_specified(&child, child.pagedir, full[0].handle, &active) == -9);
    ttf_font_process_exit(&parent);
    assert(live_buffers == 0 && spin_depth == 0);
    std::printf("FONT_API PASS: ownership, in-flight unload, fork/exec/exit, copy rollback, concurrent load, v1/v2, "
                "real L/B\n");
}
