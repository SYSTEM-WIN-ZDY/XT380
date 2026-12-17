#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

// Only the syscall/device boundary is adapted. Initialization, painting,
// authentication handling, message dispatch and the main loop are production code.
#include "../user/login/login.cpp"

static constexpr UINT32 SCREEN_WIDTH = 800, SCREEN_HEIGHT = 600;
static constexpr HDLE WINDOW_HANDLE = 42;
static std::vector<XCOLORA> pixels(SCREEN_WIDTH * SCREEN_HEIGHT);
static std::atomic<MsgPrcor> message_callback{nullptr};
static std::atomic<bool> close_entered{false}, allow_close{false}, app_returned{false};
static std::atomic<unsigned> sleep_calls{0};
static std::atomic<UINT64>   clock_ns{0};
static std::atomic<unsigned> spinner_frames{0}, held_frame{0}, released_frame{0};
static std::thread::id app_thread;
static bool                  oobe_required;
static std::atomic<bool>     window_open{false}, authenticated{false};
static INT64 authentication_result;
static std::atomic<unsigned> draw_calls{0};
static unsigned              close_calls, authentication_calls, changing_spinner_frames, loading_labels;
static int first_language, second_language;
static std::string window_title, painted_heading;
static std::vector<XCOLORA>  previous_spinner;

template <typename Predicate> static void wait_for(Predicate ready)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready())
    {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

static void record_drawing(HDLE handle)
{
    assert(handle == WINDOW_HANDLE && window_open);
    if (message_callback.load(std::memory_order_acquire) && std::this_thread::get_id() == app_thread)
    {
        UINT32 state = __atomic_load_n(&g_login_state, __ATOMIC_ACQUIRE);
        assert(!oobe_required && (state == LOGIN_AUTHENTICATING || state == LOGIN_STOPPING_ANIMATION));
    }
    else
        assert(!authenticated);
    ++draw_calls;
}

void xapi_CreateWindow(HDLE *handle, XWINDOW *window)
{
    assert(window->sets == XWIN_LOGIN);
    app_thread = std::this_thread::get_id();
    window_open = true;
    window_title = window->title;
    *handle = WINDOW_HANDLE;
}

void xapi_SetWindowTitle(HDLE handle, char *title)
{
    assert(handle == WINDOW_HANDLE && window_open && !authenticated);
    window_title = title;
}

int xapi_GetLoginLanguage(const char *username)
{
    if (!username || !*username) return first_language;
    assert(!strcmp(username, "residue-test") || !strcmp(username, "second-user"));
    return !strcmp(username, "second-user") ? second_language : first_language;
}

void xapi_GetWindowSize(HDLE handle, UINT64 *width, UINT64 *height)
{
    assert(handle == WINDOW_HANDLE);
    *width = SCREEN_WIDTH;
    *height = SCREEN_HEIGHT;
}

void SetMsgPrcor(HDLE handle, MsgPrcor callback)
{
    // The callback must not see partially initialized state or race the first frame.
    assert(handle == WINDOW_HANDLE && g_frame_drawn && draw_calls && g_oobe == oobe_required);
    assert(oobe_required || g_user_count == 2);
    message_callback.store(callback, std::memory_order_release);
}

void xapi_CloseWindow(HDLE handle)
{
    assert(std::this_thread::get_id() != app_thread);
    assert(handle == WINDOW_HANDLE && window_open && authenticated && close_calls == 0);
    assert(__atomic_load_n(&g_login_state, __ATOMIC_ACQUIRE) == LOGIN_CLOSING);
    assert(held_frame.load() == released_frame.load());
    ++close_calls;
    MsgPrcor callback = message_callback.load(std::memory_order_acquire);
    const unsigned completed_draws = draw_calls, completed_authentications = authentication_calls;
    callback(MSG_CHAR, 0, 'x');
    callback(MSG_CHAR, 0, '\n');
    callback(MSG_SPCHAR, 0, XKEY_TAB);
    callback(MSG_LBUTTON, 300, 150);
    assert(draw_calls == completed_draws && authentication_calls == completed_authentications && close_calls == 1);
    close_entered.store(true, std::memory_order_release);
    wait_for([] { return allow_close.load(std::memory_order_acquire); });
    assert(!app_returned.load(std::memory_order_acquire));
    std::fill(pixels.begin(), pixels.end(), XCOLORA{});
    window_open = false;
}

void xapi_Sleep(UINT64 milliseconds)
{
    assert(milliseconds == 30 || milliseconds == 1);
    // Advance the test clock faster to cover arc growth, shrinkage and wraparound.
    if (std::this_thread::get_id() == app_thread) clock_ns.fetch_add(milliseconds * 10000000);
    sleep_calls.fetch_add(1, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

UINT64 xapi_GetTimeNano()
{
    return clock_ns.load();
}

UINT64 xapi_UserOobeRequired()
{
    return oobe_required;
}

UINT64 xapi_UserList(LoginUserInfo *users, UINT64 count)
{
    assert(!oobe_required && count >= 2);
    strcpy(users[0].name, "residue-test");
    strcpy(users[1].name, "second-user");
    return 2;
}

static UINT64 authenticate(const char *username, const char *password)
{
    assert(window_open && strcmp(username, "residue-test") == 0 && strcmp(password, "test") == 0);
    ++authentication_calls;
    authenticated = authentication_result == 0;
    return (UINT64)authentication_result;
}

UINT64 xapi_UserLogin(const char *username, const char *password)
{
    assert(!oobe_required);
    assert(__atomic_load_n(&g_login_state, __ATOMIC_ACQUIRE) == LOGIN_AUTHENTICATING);
    assert(loading_labels == authentication_calls + 1);
    Rect submit = login_submit_rect();
    // The former password box and button must both be wallpaper now.
    for (int x : {LOGIN_INPUT_RECT.x + 100, submit.x + 2})
    {
        XCOLORA pixel = pixels[(LOGIN_INPUT_RECT.y + 4) * SCREEN_WIDTH + x];
        assert(pixel.Red == (BLUE >> 24) && pixel.Green == ((BLUE >> 16) & 255));
    }
    MsgPrcor callback = message_callback.load();
    callback(MSG_CHAR, 0, 'x');
    callback(MSG_CHAR, 0, '\n');
    callback(MSG_SPCHAR, 0, XKEY_BACKSPACE);
    callback(MSG_LBUTTON, 100, 135);
    callback(MSG_LBUTTON, submit.x + 2, submit.y + 2);
    assert(!strcmp(g_password, "test") && g_selected_user == 0);
    // Authentication remains blocked across multiple visibly different frames.
    unsigned target = (authentication_calls + 1) * 8;
    wait_for([&] { return held_frame.load(std::memory_order_acquire) == target; });
    assert(changing_spinner_frames >= authentication_calls * 6 + 5);
    return authenticate(username, password);
}

UINT64 xapi_UserCreateFirst(const char *username, const char *password)
{
    assert(oobe_required);
    return authenticate(username, password);
}

XFILE *xapi_OpenFile(const char *)
{
    return nullptr;
}

void xapi_CloseFile(XFILE *) {}

void xapi_GetPicSize(UINT32 *width, UINT32 *height, const char *)
{
    *width = *height = 0; // Exercise the production solid-color background fallback.
}

void xapi_DrawPicture(HDLE handle, UINT32 x, UINT32 y, UINT32 width, UINT32 height, char *)
{
    xapi_DrawRect(handle, x, y, x + width - 1, y + height - 1, WHITE, true);
}

void xapi_DrawRect(HDLE handle, UINT32 x1, UINT32 y1, UINT32 x2, UINT32 y2, UINT32 color, bool)
{
    record_drawing(handle);
    assert(x1 <= x2 && x2 < SCREEN_WIDTH && y1 <= y2 && y2 < SCREEN_HEIGHT);
    XCOLORA pixel = {(uint8_t)(color >> 24), (uint8_t)(color >> 16), (uint8_t)(color >> 8), (uint8_t)color};
    for (UINT32 y = y1; y <= y2; ++y)
        std::fill(pixels.begin() + y * SCREEN_WIDTH + x1, pixels.begin() + y * SCREEN_WIDTH + x2 + 1, pixel);
}

void xapi_DrawTextTop(HDLE handle, INT32 x, INT32 y, char *, UINT32, UINT32 color)
{
    record_drawing(handle);
    assert(x >= 0 && y >= 0 && (UINT32)x < SCREEN_WIDTH && (UINT32)y < SCREEN_HEIGHT);
    pixels[y * SCREEN_WIDTH + x] = {(uint8_t)(color >> 24), (uint8_t)(color >> 16), (uint8_t)(color >> 8),
                                  (uint8_t)color};
}

INT64 xapi_GetTextMetrics(const XTextStyle *style, const char *text, XTextMetrics *metrics)
{
    *metrics = {};
    metrics->ascent = style->size;
    metrics->descent = style->size / 3;
    metrics->line_height = metrics->ascent + metrics->descent;
    metrics->reference_top = -(INT32)style->size;
    metrics->ch_width = style->size / 2;
    unsigned glyphs = 0;
    for (const unsigned char *p = (const unsigned char *)text; p && *p; ++p)
        if ((*p & 0xc0) != 0x80) ++glyphs;
    metrics->advance_x = glyphs * metrics->ch_width;
    metrics->ink_right = metrics->advance_x;
    metrics->ink_bottom = style->size;
    return 0;
}

INT64 xapi_GetTextPosition(const XTextStyle *style, const char *, UINT32 offset, INT32 *position)
{
    *position = offset * (style->size / 2);
    return 0;
}

INT64 xapi_DrawTextEx(HDLE handle, INT32 x, INT32 y, const char *text, const XTextStyle *style,
                      UINT32 color, const XTextRect *clip)
{
    if (style->size >= 24) painted_heading = text;
    if (!strcmp(text, xj380_tr_key_lang(g_language, "login.ui.signing_in"))) ++loading_labels;
    if (style->anchor == XTEXT_ANCHOR_BASELINE) y -= style->size;
    if (clip)
    {
        assert(clip->x >= 0 && clip->y >= 0 && clip->width > 0 && clip->height > 0);
        assert(clip->x + clip->width <= (INT32)SCREEN_WIDTH && clip->y + clip->height <= (INT32)SCREEN_HEIGHT);
        x = std::max(x, clip->x);
        y = std::max(y, clip->y);
    }
    xapi_DrawTextTop(handle, x, y, const_cast<char *>(text), style->size, color);
    return 0;
}

void xapi_DrawTextInRect(HDLE handle, INT32 x, INT32 y, INT32 width, INT32 height,
                        char *text, UINT32 size, UINT32 color)
{
    xapi_DrawTextTop(handle, x + width / 2, y + (height - size) / 2, text, size, color);
}

void xapi_ReadBufferA(HDLE handle, UINT32 x, UINT32 y, UINT32 width, UINT32 height, XCOLOR *buffer)
{
    record_drawing(handle);
    assert(x + width <= SCREEN_WIDTH && y + height <= SCREEN_HEIGHT);
    auto *target = (XCOLORA *)buffer;
    for (UINT32 row = 0; row < height; ++row)
        std::copy_n(pixels.begin() + (y + row) * SCREEN_WIDTH + x, width, target + row * width);
}

void xapi_WriteBufferA(HDLE handle, UINT32 x, UINT32 y, UINT32 width, UINT32 height, XCOLORA *buffer)
{
    record_drawing(handle);
    assert(x + width <= SCREEN_WIDTH && y + height <= SCREEN_HEIGHT);
    for (UINT32 row = 0; row < height; ++row)
        std::copy_n(buffer + row * width, width, pixels.begin() + (y + row) * SCREEN_WIDTH + x);
    if (std::this_thread::get_id() == app_thread)
    {
        assert(width == LOGIN_SPINNER_SIZE && height == LOGIN_SPINNER_SIZE);
        const unsigned center = 17 * width + 17;
        assert(!memcmp(buffer + center, g_spinner_background + center, sizeof(XCOLORA)));
        assert(!memcmp(buffer, g_spinner_background, sizeof(XCOLORA)));
        unsigned foreground = 0, antialiased = 0;
        for (unsigned i = 0; i < width * height; ++i)
        {
            foreground  += buffer[i].Red > g_spinner_background[i].Red;
            antialiased += buffer[i].Red > g_spinner_background[i].Red && buffer[i].Red < 255;
        }
        assert(foreground > 20 && antialiased > 10);
        if (!previous_spinner.empty() && memcmp(previous_spinner.data(), buffer, width * height * sizeof(XCOLORA)))
            ++changing_spinner_frames;
        previous_spinner.assign(buffer, buffer + width * height);
        unsigned frame = spinner_frames.fetch_add(1) + 1;
        if (frame % 8 == 0)
        {
            // Hold a drawing syscall across authentication's return. The UI
            // must drain it before it can restore controls or close the window.
            held_frame.store(frame, std::memory_order_release);
            wait_for([&] { return released_frame.load(std::memory_order_acquire) >= frame; });
        }
    }
}

void xapi_RefreshWindow(HDLE handle)
{
    record_drawing(handle);
}

void xapi_RefreshPartWindow(HDLE handle, UINT32, UINT32, UINT32, UINT32)
{
    record_drawing(handle);
}

static void type_text(MsgPrcor callback, const char *text)
{
    for (; *text; ++text) callback(MSG_CHAR, 0, *text);
}

static void submit(MsgPrcor callback, const char *method)
{
    if (strcmp(method, "enter") == 0) callback(MSG_CHAR, 0, '\n');
    else if (strcmp(method, "special-enter") == 0) callback(MSG_SPCHAR, 0, XKEY_ENTER);
    else
    {
        Rect rectangle = oobe_required ? OOBE_SUBMIT_RECT : login_submit_rect();
        int y = strcmp(method, "mouse-top") == 0 ? rectangle.y + 2 : rectangle.y + rectangle.h / 2;
        callback(MSG_LBUTTON, rectangle.x + rectangle.w / 2, y);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    oobe_required = strcmp(argv[1], "oobe") == 0;
    first_language = atoi(argv[4]);
    second_language = (first_language + 1) % XJ380_LANGUAGE_COUNT;
    const bool retry = strcmp(argv[3], "retry") == 0;
    std::thread app([] {
        assert(login_main_impl(0, nullptr, nullptr) == 0);
        app_returned.store(true, std::memory_order_release);
    });
    wait_for([] { return message_callback.load(std::memory_order_acquire) != nullptr; });
    std::thread message([&] {
        MsgPrcor callback = message_callback.load(std::memory_order_acquire);
        assert(g_language == first_language);
        assert(window_title == xj380_tr_key_lang(first_language, "login.ui.sign_in"));
        const char *heading = oobe_required ? "login.ui.welcome_to_xj380" : "login.ui.sign_in";
        assert(painted_heading == xj380_tr_key_lang(first_language, heading));
        if (!oobe_required)
        {
            type_text(callback, "old-password");
            strcpy(g_message, "old account error");
            callback(MSG_LBUTTON, 100, 135);
            assert(g_selected_user == 1 && g_language == second_language);
            assert(!g_password[0] && !g_message[0]);
            assert(g_login_input_cache.rect.x == LOGIN_INPUT_RECT.x);
            assert(window_title == xj380_tr_key_lang(second_language, "login.ui.sign_in"));
            assert(painted_heading == window_title);
            type_text(callback, "other-password");
            callback(MSG_LBUTTON, 100, 135);
            assert(g_selected_user == 0 && g_language == first_language);
            assert(!g_password[0] && g_login_input_cache.rect.x == LOGIN_INPUT_RECT.x);
            assert(painted_heading == xj380_tr_key_lang(first_language, "login.ui.sign_in"));
        }
        if (oobe_required)
        {
            // Invalid first-account input must leave the UI active and usable.
            callback(MSG_CHAR, 0, '\n');
            assert(!authentication_calls && !close_calls && g_message[0]);
            type_text(callback, "residue-test");
            callback(MSG_SPCHAR, 0, XKEY_TAB);
        }
        type_text(callback, "test");
        if (oobe_required)
        {
            callback(MSG_SPCHAR, 0, XKEY_TAB);
            type_text(callback, "test");
        }
        if (retry)
        {
            authentication_result = oobe_required ? -5 : -13;
            unsigned before = draw_calls;
            submit(callback, argv[2]);
            assert(authentication_calls == 1 && !close_calls && window_open && !authenticated);
            assert(draw_calls > before && g_message[0] && !g_oobe_submitting);
            if (!oobe_required)
            {
                assert(__atomic_load_n(&g_login_state, __ATOMIC_ACQUIRE) == LOGIN_ACTIVE);
                assert(pixels[(LOGIN_INPUT_RECT.y + 4) * SCREEN_WIDTH + LOGIN_INPUT_RECT.x + 100].Red == 255);
                Rect submit = login_submit_rect();
                assert(pixels[(submit.y + 2) * SCREEN_WIDTH + submit.x + 2].Red == 255);
            }
        }
        if (retry)
        {
            assert(!g_password[0] && !g_confirm[0]);
            if (oobe_required)
            {
                g_focus = 1;
                type_text(callback, "test");
                callback(MSG_SPCHAR, 0, XKEY_TAB);
            }
            type_text(callback, "test");
        }
        authentication_result = 0;
        submit(callback, argv[2]);
        assert(!window_open && g_handle == 0 && close_calls == 1);
        assert(__atomic_load_n(&g_login_state, __ATOMIC_ACQUIRE) == LOGIN_CLOSED);
        const unsigned completed_draws = draw_calls, completed_authentications = authentication_calls;
        const int completed_focus = g_focus;
        char completed_password[sizeof(g_password)];
        memcpy(completed_password, g_password, sizeof(g_password));
        // Simulate queued characters, key repeat and duplicate mouse submissions.
        for (unsigned i = 0; i < 64; ++i)
        {
            callback(MSG_CHAR, 0, 'x');
            callback(MSG_CHAR, 0, '\n');
            callback(MSG_SPCHAR, 0, XKEY_TAB);
            callback(MSG_SPCHAR, 0, XKEY_BACKSPACE);
            callback(MSG_LBUTTON, 300, 150);
            submit(callback, argv[2]);
        }
        assert(draw_calls == completed_draws && authentication_calls == completed_authentications && close_calls == 1);
        assert(g_focus == completed_focus && memcmp(g_password, completed_password, sizeof(g_password)) == 0);
        for (const auto &pixel : pixels) assert(pixel.Alpha == 0);
    });
    if (!oobe_required)
    {
        for (unsigned attempt = 1; attempt <= (retry ? 2U : 1U); ++attempt)
        {
            unsigned frame = attempt * 8;
            wait_for([&] { return held_frame.load(std::memory_order_acquire) == frame; });
            wait_for([] { return __atomic_load_n(&g_login_state, __ATOMIC_ACQUIRE) == LOGIN_STOPPING_ANIMATION; });
            assert(window_open && !close_entered.load() && !app_returned.load());
            released_frame.store(frame, std::memory_order_release);
        }
    }
    wait_for([] { return close_entered.load(std::memory_order_acquire); });
    assert(__atomic_load_n(&g_login_state, __ATOMIC_ACQUIRE) == LOGIN_CLOSING);
    unsigned before = sleep_calls.load(std::memory_order_acquire);
    wait_for([&] { return sleep_calls.load(std::memory_order_acquire) > before + 1; });
    assert(!app_returned.load(std::memory_order_acquire));
    allow_close.store(true, std::memory_order_release);
    message.join();
    app.join();
    assert(app_returned.load(std::memory_order_acquire));
    printf("%s %s %s: close_before_exit=passed queued_input=ignored residue=0\n", argv[1], argv[2], argv[3]);
    for (auto &cache : g_input_cache) free_region_cache(&cache);
    free_region_cache(&g_message_cache);
    free_region_cache(&g_login_input_cache);
    free_region_cache(&g_login_message_cache);
}
