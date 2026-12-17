// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <errno.h>
#include "xauth.h"
#include "xpaint.h"
#include "xime.h"
#include "permission_types.h"
using UINT64 = uint64_t;
using INT64 = int64_t;
using HDLE = uint64_t;
static HDLE handle = 1;
static bool password_context;
XImeResult xapi_ImeSetContext(const XImeContext *context)
{
    assert(context->window == handle);
    password_context = context->flags == XIME_CONTEXT_PASSWORD;
    return 0;
}
static UINT64 win_width = 1024, win_height = 768, now = 100;
enum { CM_BODY = 2, MSG_CHAR, MSG_SPCHAR, MSG_LBUTTON, MSG_CRL, MSG_RESIZE, MSG_ROLLER };
enum { XKEY_ESC = 128, XKEY_BACKSPACE, XKEY_TAB, XKEY_ENTER };
static int verify_calls, change_calls;
static std::vector<std::string> painted;
static std::vector<XPaintControl> controls;
static int read_settings_language() { return 0; }
#include "cm_catalog.inc"
static UINT64 ctrlmenu_clock_ns() { return now; }
static void ctrlmenu_invalidate(unsigned) {}
static void ctrlmenu_render_pending() {}
static HDLE ctrlmenu_draw_handle() { return 1; }
static void ctrlmenu_reset_controls() { controls.clear(); }
static XPaintControl *ctrlmenu_control(unsigned type, UINT64 key, int, int, const char *text = nullptr)
{
    controls.emplace_back();
    controls.back().type = type;
    controls.back().key = key;
    if (text) strcpy(controls.back().text, text);
    return &controls.back();
}
static void xapi_SendAppMessage(char *, char *) {}
static void xapi_DrawRect(HDLE, int, int, int, int, uint32_t, bool) {}
static void xtext_draw_ui_rect(HDLE, int, int, int, int, const char *text, int, uint32_t) { painted.emplace_back(text); }
static void xtext_draw_ui_wrapped_rect(HDLE, int, int, int, int, const char *text, int, uint32_t, int)
{
    painted.emplace_back(text);
}
int64_t xapi_GetAccountInfo(XAccountInfo *info)
{
    *info = {};
    strcpy(info->username, "current-account");
    info->user_type = XUT_Custom;
    info->permissions = XPERM_R | XPERM_CS;
    return 0;
}
int64_t xapi_UserVerifyPassword(const char *password, uint8_t authorization[XAUTH_TOKEN_BYTES])
{
    ++verify_calls;
    if (strcmp(password, "old-pass")) return -EACCES;
    memset(authorization, 7, XAUTH_TOKEN_BYTES);
    return 0;
}
int64_t xapi_UserChangePassword(const char *password, const uint8_t authorization[XAUTH_TOKEN_BYTES])
{
    ++change_calls;
    assert(!strcmp(password, "new-pass"));
    for (unsigned i = 0; i < XAUTH_TOKEN_BYTES; ++i) assert(authorization[i] == 7);
    return 0;
}
void cm_account_close();
void cm_account_refresh();
#include "cm_account_production.inc"

static void text(const char *value)
{
    for (; *value; ++value) assert(cm_account_event(MSG_CHAR, 0, *value));
}
static void key(UINT64 value) { assert(cm_account_event(MSG_SPCHAR, 0, value)); }
static void secrets_cleared()
{
    for (const auto &buffer : passwords) for (char byte : buffer) assert(!byte);
    for (uint8_t byte : grant) assert(!byte);
}
int main()
{
    cm_account_open();
    assert(dialog == CURRENT_PASSWORD);
    assert(password_context);
    text("wrong");
    key(XKEY_ENTER);
    assert(dialog == CURRENT_PASSWORD && verify_calls == 1 && change_calls == 0);
    secrets_cleared();
    text("old-pass");
    painted.clear();
    cm_account_paint();
    for (const auto &label : painted) assert(label.find("old-pass") == std::string::npos);
    for (const auto &control : controls) assert(control.type != XPAINT_TEXT_INPUT);
    key(XKEY_ENTER);
    assert(dialog == NEW_PASSWORD && verify_calls == 2);
    assert(cm_account_stale_event(now));
    assert(!cm_account_stale_event(now + 1));
    text("new-pass");
    key(XKEY_TAB);
    text("different");
    key(XKEY_ENTER);
    assert(dialog == NEW_PASSWORD && change_calls == 0 && !passwords[1][0]);
    text("new-pass");
    key(XKEY_ENTER);
    assert(dialog == COMPLETE && change_calls == 1);
    secrets_cleared();
    key(XKEY_ESC);
    assert(!cm_account_modal_active());
    assert(!password_context);
    cm_account_open();
    text("old-pass");
    key(XKEY_ENTER);
    text("new-pass");
    now += 60000000000ULL;
    cm_account_tick(now);
    assert(dialog == CURRENT_PASSWORD && change_calls == 1);
    secrets_cleared();
    assert(cm_account_event(MSG_ROLLER, 8, 0));
    text("residue");
    cm_account_event(MSG_CRL, cancel_id, 0);
    secrets_cleared();
    assert(!cm_account_modal_active() && !cm_account_event(MSG_CRL, submit_id, 0));
    char value[128];
    assert(cm_account_resolve("@account_name", value, sizeof(value)) && !strcmp(value, "current-account"));
    assert(cm_account_resolve("@account_r", value, sizeof(value)) && !strcmp(value, "允许"));
    assert(cm_account_resolve("@account_sw", value, sizeof(value)) && !strcmp(value, "未授予"));
    puts("password modal verification, confirmation, masked input, cancellation and timeout: passed");
}
