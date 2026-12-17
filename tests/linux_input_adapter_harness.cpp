// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include "user/xapi/include/xime.h"
#include "user/xapi/include/ime_utf8.h"

struct Client { int session; };
struct NativeWindow
{
    Client *client;
    uint32_t surface, handle, text_control;
    uint64_t ime_token;
};
struct NativeEvent { unsigned window; uint64_t type, high, low; };
static NativeWindow *keyboard_window;
static uint64_t next_ime_token;
static XImeContext last;
static bool reject;
static std::string received;

extern "C" XImeResult xapi_ImeSetContext(const XImeContext *context)
{
    assert(context->size == sizeof(last) && context->version == XIME_ABI_VERSION);
    last = *context;
    return reject ? -1 : 0;
}

static void serial(const char *) { assert(reject); }

#ifdef XJ380_XWAYLAND_ADAPTER
static int x11_manager = 22;
namespace xjx11
{
bool commit_text(int manager, uint32_t surface, uint32_t control, uint32_t packed)
{
    assert(manager == x11_manager && surface == 3 && control == 7);
    char text[5] = {};
    memcpy(text, &packed, 4);
    received += text;
    return true;
}
}
#else
namespace xjwayland
{
bool commit_text(int session, uint32_t surface, const char *text)
{
    assert(session == 42 && surface == 3);
    received += text;
    return true;
}
}
#endif
#include "adapter.inc"

int main()
{
    Client client = {42};
    NativeWindow first = {&client, 3, 90, 0, 0}, second = {&client, 5, 91, 0, 0};
    keyboard_window = &first;
    set_text_context(&second, 7, 1, 1);
    assert(!second.ime_token);
    set_text_context(&first, 7, -100, INT64_MAX);
    uint64_t token = first.ime_token;
    assert(token && token == last.control && last.window == 90 && last.flags == XIME_CONTEXT_ENABLED);
    assert(last.caret_x == 0 && last.caret_y == 16384);
    set_text_context(&first, 7, 12, 15);
    assert(last.control == token && last.caret_x == 12 && last.caret_y == 15);
    auto commit = [&](uint64_t value) { assert(commit_native_text(first, {0, 0, token, value})); };
    commit(0); commit(0xc0); commit(0x0080a0ed); commit(0x00010041); commit(1ULL << 48 | 'x');
    assert(received.empty());
    commit('A'); commit(0xa0bde4); commit(0xbda5e5); commit(0x80989ff0);
    assert(received == "A你好😀");
    received.clear();
    keyboard_window = &second;
    commit('a');
    keyboard_window = &first;
    set_text_context(&first, 0, 0, 0);
    assert(!last.flags && !first.ime_token);
    set_text_context(&first, 7, 1, 2);
    assert(first.ime_token != token);
    commit('b');
    token = first.ime_token;
    set_text_context(&first, 7, 0, 0, true);
    assert(last.flags == XIME_CONTEXT_PASSWORD && !last.control);
    commit('c');
    set_text_context(&first, 7, 0, 0);
    commit('d');
    token = first.ime_token;
    set_text_context(&first, 8, 0, 0);
    commit('e');
    token = first.ime_token;
    reject = true;
    set_text_context(&first, 8, 20, 30);
    commit('f');
    assert(received.empty());
}
