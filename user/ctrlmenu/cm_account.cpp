// SPDX-License-Identifier: Apache-2.0
#include <x3api.h>
#include <xauth.h>
#include <xime.h>
#include <xtext_layout.h>
#include <krlibc.h>
#include <errno.h>
#include "cm_proto.h"

namespace
{
XAccountInfo account;
INT64 account_error = -EACCES;
enum PasswordDialog { CLOSED, CURRENT_PASSWORD, NEW_PASSWORD, COMPLETE };
PasswordDialog dialog;
char passwords[2][XAUTH_PASSWORD_BYTES];
uint8_t grant[XAUTH_TOKEN_BYTES];
int focused;
char status[192];
UINT64 deadline;
UINT64 input_after;
bool submitting;
const UINT64 cancel_id = 1600001, submit_id = 1600002;

void erase(void *data, size_t bytes)
{
    volatile uint8_t *cursor = (volatile uint8_t *)data;
    while (bytes--) *cursor++ = 0;
}

void message(const char *key)
{
    snprintf(status, sizeof(status), "%s", xj380_tr_key_lang(read_settings_language(), key));
}

void clear_secrets()
{
    erase(passwords, sizeof(passwords));
    erase(grant, sizeof(grant));
    focused = 0;
}

bool password_input_context(bool enabled)
{
    XImeContext context = {};
    context.size = sizeof(context);
    context.version = XIME_ABI_VERSION;
    context.window = handle;
    context.flags = enabled ? XIME_CONTEXT_PASSWORD : 0;
    return xapi_ImeSetContext(&context) == 0;
}

void geometry(int *x, int *y, int *width, int *height)
{
    *width = (int)win_width - 32;
    if (*width > 560) *width = 560;
    *height = 310;
    *x = ((int)win_width - *width) / 2;
    *y = ((int)win_height - *height) / 2;
    if (*y < 122) *y = 122;
}

void failed(INT64 error)
{
    clear_secrets();
    dialog = CURRENT_PASSWORD;
    deadline = ctrlmenu_clock_ns() + 120000000000ULL;
    if (error == -EAGAIN)
        message("ctrlmenu.account.too_many_attempts_wait_before_verifying_again");
    else if (error == -EACCES)
        message("ctrlmenu.account.incorrect_password_or_expired_verification_try_again");
    else if (error == -ESTALE)
        message("ctrlmenu.account.the_account_password_changed_verify_again");
    else
        message("ctrlmenu.account.unable_to_complete_the_operation_check_account_storage");
}

void submit()
{
    if (dialog == COMPLETE) { cm_account_close(); return; }
    if (dialog == CURRENT_PASSWORD)
    {
        // Legacy accounts may have an empty password; the kernel decides.
        submitting = true;
        message("ctrlmenu.account.verifying_the_current_password_please_wait");
        ctrlmenu_invalidate(CM_BODY);
        ctrlmenu_render_pending();
        INT64 error = xapi_UserVerifyPassword(passwords[0], grant);
        input_after = ctrlmenu_clock_ns();
        submitting = false;
        erase(passwords, sizeof(passwords));
        if (error) failed(error);
        else
        {
            dialog = NEW_PASSWORD;
            focused = 0;
            deadline = ctrlmenu_clock_ns() + 55000000000ULL;
            message("ctrlmenu.account.password_verified_enter_and_confirm_a_new_password");
        }
    }
    else if (dialog == NEW_PASSWORD)
    {
        if (!passwords[0][0]) message("ctrlmenu.account.the_new_password_cannot_be_empty");
        else if (strcmp(passwords[0], passwords[1]))
        {
            erase(passwords[1], sizeof(passwords[1]));
            focused = 1;
            message("ctrlmenu.account.the_passwords_do_not_match_confirm_again");
        }
        else
        {
            submitting = true;
            message("ctrlmenu.account.saving_the_new_password_please_wait");
            ctrlmenu_invalidate(CM_BODY);
            ctrlmenu_render_pending();
            INT64 error = xapi_UserChangePassword(passwords[0], grant);
            input_after = ctrlmenu_clock_ns();
            submitting = false;
            clear_secrets();
            if (error)
            {
                failed(error);
                if (error == -EIO)
                    message("ctrlmenu.account.save_was_not_confirmed_check_the_disk_and_try_verifying_with_the_");
            }
            else
            {
                dialog = COMPLETE;
                cm_account_refresh();
                message("ctrlmenu.account.password_changed_use_the_new_password_next_time");
            }
        }
    }
    ctrlmenu_invalidate(CM_BODY);
}
}

void cm_account_refresh()
{
    account_error = xapi_GetAccountInfo(&account);
}

bool cm_account_resolve(const char *key, char *buffer, size_t capacity)
{
    if (strncmp(key, "@account_", 9)) return false;
    const char *value = (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.unavailable");
    if (!account_error)
    {
        if (!strcmp(key, "@account_name")) value = account.username;
        else if (!strcmp(key, "@account_role"))
        {
            switch (account.user_type)
            {
            case XUT_Admin: value = (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.administrator"); break;
            case XUT_Visitor: value = (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.visitor"); break;
            case XUT_Custom: value = (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.custom"); break;
            default: break;
            }
        }
        else
        {
            const char *keys[] = {"@account_r", "@account_w", "@account_cs", "@account_nv",
                                  "@account_sv", "@account_sr", "@account_sw"};
            const unsigned bits[] = {XPERM_R, XPERM_W, XPERM_CS, XPERM_NV, XPERM_SV, XPERM_SR, XPERM_SW};
            for (unsigned i = 0; i < 7; ++i)
                if (!strcmp(key, keys[i]))
                    value = account.permissions & bits[i] ? (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.allowed") : (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.not_granted");
        }
    }
    snprintf(buffer, capacity, "%s", value);
    return true;
}

bool cm_account_modal_active() { return dialog != CLOSED; }

bool cm_account_stale_event(UINT64 timestamp)
{
    return dialog != CLOSED && timestamp <= input_after;
}

void cm_account_open()
{
    clear_secrets();
    cm_account_refresh();
    if (account_error)
    {
        xapi_SendAppMessage((char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.user"), (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.cannot_read_the_current_account_sign_in_again"));
        return;
    }
    if (!password_input_context(true))
    {
        xapi_SendAppMessage((char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.user"),
                             (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.cannot_protect_password_input_reopen_control_center"));
        return;
    }
    dialog = CURRENT_PASSWORD;
    input_after = ctrlmenu_clock_ns();
    status[0] = 0;
    deadline = ctrlmenu_clock_ns() + 120000000000ULL;
    ctrlmenu_invalidate(CM_BODY);
}

void cm_account_close()
{
    if (dialog != CLOSED) (void)password_input_context(false);
    clear_secrets();
    dialog = CLOSED;
    status[0] = 0;
    deadline = 0;
    input_after = 0;
    ctrlmenu_invalidate(CM_BODY);
}

void cm_account_tick(UINT64 now)
{
    if (dialog != CLOSED && dialog != COMPLETE && now >= deadline)
    {
        clear_secrets();
        dialog = CURRENT_PASSWORD;
        deadline = now + 120000000000ULL;
        message("ctrlmenu.account.verification_timed_out_enter_the_current_password_again");
        ctrlmenu_invalidate(CM_BODY);
    }
}

bool cm_account_event(UINT64 type, UINT64 high, UINT64 low)
{
    if (dialog == CLOSED || type == MSG_RESIZE) return false;
    if (type == MSG_CRL)
    {
        if (high == cancel_id) cm_account_close();
        else if (high == submit_id) submit();
    }
    else if (type == MSG_CHAR || type == MSG_SPCHAR)
    {
        if (low == XKEY_ESC || low == 27) cm_account_close();
        else if (low == XKEY_ENTER || low == '\n') submit();
        else if (dialog != COMPLETE)
        {
            if (low == XKEY_TAB || low == '\t') focused = dialog == NEW_PASSWORD ? 1 - focused : 0;
            else
            {
                size_t length = strlen(passwords[focused]);
                if ((low == XKEY_BACKSPACE || low == '\b') && length) passwords[focused][length - 1] = 0;
                else if (type == MSG_CHAR && low >= 32 && low < 127 && length + 1 < XAUTH_PASSWORD_BYTES)
                {
                    passwords[focused][length] = (char)low;
                    passwords[focused][length + 1] = 0;
                }
            }
            ctrlmenu_invalidate(CM_BODY);
        }
    }
    else if (type == MSG_LBUTTON && dialog != COMPLETE)
    {
        int x, y, width, height;
        geometry(&x, &y, &width, &height);
        if ((int)high >= x + 20 && (int)high < x + width - 20)
            for (int i = 0; i < (dialog == NEW_PASSWORD ? 2 : 1); ++i)
                if ((int)low >= y + 91 + i * 58 && (int)low < y + 125 + i * 58) focused = i;
        ctrlmenu_invalidate(CM_BODY);
    }
    return true; // All underlying navigation and controls are blocked.
}

void cm_account_paint()
{
    if (dialog == CLOSED) return;
    ctrlmenu_reset_controls();
    int x, y, width, height;
    geometry(&x, &y, &width, &height);
    HDLE surface = ctrlmenu_draw_handle();
    xapi_DrawRect(surface, x, y, x + width, y + height, 0x12324aff, true);
    xtext_draw_ui_rect(surface, x + 20, y + 10, width - 40, 38,
                       (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.change_password"), 20, 0xffffffff);
    xtext_draw_ui_rect(surface, x + 20, y + 48, width - 40, 26, account.username, 14, 0xc8f7ffff);
    if (dialog != COMPLETE)
        for (int i = 0; i < (dialog == NEW_PASSWORD ? 2 : 1); ++i)
        {
            int top = y + 74 + i * 58;
            char *label = dialog == CURRENT_PASSWORD ? (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.current_password") :
                          i == 0 ? (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.new_password") : (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.confirm_new_password");
            xtext_draw_ui_rect(surface, x + 20, top, width - 40, 20, label, 11, 0xffffffff);
            xapi_DrawRect(surface, x + 20, top + 21, x + width - 20, top + 53,
                           focused == i ? 0x1d4c69ff : 0x173c58ff, true);
            char masked[XAUTH_PASSWORD_BYTES] = {};
            size_t length = strlen(passwords[i]);
            memset(masked, '*', length);
            xtext_draw_ui_rect(surface, x + 28, top + 21, width - 56, 32, masked, 14, 0xffffffff);
        }
    xtext_draw_ui_wrapped_rect(surface, x + 20, y + 200, width - 40, 56,
                               status[0] ? status : (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.enter_the_current_password_to_continue"),
                               11, 0xc8f7ffff, 10);
    if (submitting) return;
    ctrlmenu_control(XPAINT_BUTTON, cancel_id, x + width - 82, y + height - 40,
                     dialog == COMPLETE ? (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.close") : (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.cancel"));
    if (dialog != COMPLETE)
        ctrlmenu_control(XPAINT_BUTTON, submit_id, x + width - 164, y + height - 40,
                         dialog == CURRENT_PASSWORD ? (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.verify") : (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.account.save"));
}
