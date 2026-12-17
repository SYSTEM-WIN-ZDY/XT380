#include "browser_fetch.h"
#include "browser_image_decode.h"
#include "browser_platform.h"
#include "browser_events.h"
#include "browser_parser_memory.h"
#include <litehtml.h>
#include <litehtml/url.h>
#include "../include/xapi_json.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <string>
#include <vector>
#include <cassert>
#include <stdexcept>
#include <thread>
#include <chrono>
#include <map>

// Only access control changes in the harness; every tested implementation is
// compiled directly from the production source, including the real renderer.
#define private public
#include "../user/browser/browser_app.cpp"
#undef private

static std::string response_body = "<html><body>first version</body></html>";
static std::string response_charset;
static unsigned requests;
static bool stop_on_fetch;
static std::map<std::string, BrowserFetchResult> routed_responses;
static std::vector<std::string> request_urls;
static std::vector<std::string> serial_messages;
enum class FetchAction { None, FindNext, Supersede, Stop, Throw };
static FetchAction fetch_action;
static std::string action_url;
static const std::string successor_url = "https://example.test/successor";
struct DrawCall { HDLE target; unsigned x, y, width, height; };
static std::vector<DrawCall> rectangles, writes;
static bool capture_image_pixels = false;
static XCOLORA image_background {1, 2, 3, 255};
static std::vector<XCOLORA> uploaded_image_pixels;
static XImeContext last_ime {};
static unsigned int text_measurements = 0, marker_draws = 0;
struct PasteFixture
{
    XClipInfo info {};
    std::string text;
};
static std::map<XClipU64, PasteFixture> paste_fixtures;
static std::vector<XClipU64> finished_pastes;
static std::string clipboard_text;
static constexpr unsigned canvas_width = 800, canvas_height = 800;
static std::vector<XCOLORA> framebuffer(canvas_width * canvas_height);
static bool throw_header_paint;


BrowserFetchResult browser_fetch_url(const std::string &url, const BrowserFetchOptions &options)
{
    ++requests;
    request_urls.push_back(url);
    BrowserFetchResult result;
    if (fetch_action != FetchAction::None && url == action_url && g_app != nullptr)
    {
        const auto action = fetch_action;
        fetch_action = FetchAction::None;
        if (action == FetchAction::Throw) throw std::runtime_error("injected resource failure");
        if (action == FetchAction::Stop) g_app->enqueue_message(MSG_LBUTTON, g_app->chrome_layout().reload.x + 16, g_app->chrome_layout().reload.y + 16);
        if (action == FetchAction::FindNext)
        {
            g_app->enqueue_message(MSG_LBUTTON, g_app->chrome_layout().find_next.x + 14, g_app->chrome_layout().find_next.y + 16);
            g_app->enqueue_message(MSG_SPCHAR, 0, BROWSER_KEY_F3);
        }
        if (action == FetchAction::Supersede)
        {
            g_app->enqueue_message(MSG_LBUTTON, g_app->chrome_layout().address_text.x + 10, g_app->chrome_layout().address_text.y + 5);
            for (const unsigned char ch : successor_url) g_app->enqueue_message(MSG_CHAR, 0, ch);
            g_app->enqueue_message(MSG_SPCHAR, 0, '\n');
        }
    }
    if (stop_on_fetch && g_app != nullptr) g_app->enqueue_message(MSG_LBUTTON, g_app->chrome_layout().reload.x + 16, g_app->chrome_layout().reload.y + 16);
    if (options.keep_running && !options.keep_running(options.user_data))
    {
        result.cancelled = true;
        return result;
    }
    result.ok = true;
    result.status_code = 200;
    result.final_url = url;
    result.content_type = "text/html";
    result.charset = response_charset;
    result.body = response_body;
    if (routed_responses.count(url)) return routed_responses.at(url);
    return result;
}

struct BrowserFetchTask::Impl
{
    std::string url;
    BrowserFetchOptions options;
    BrowserFetchResult response;
    unsigned polls = 0;
    bool finished = false, started = false;
};
BrowserFetchTask::BrowserFetchTask(const std::string &url, const BrowserFetchOptions &options) : impl_(new Impl)
{
    impl_->url = url;
    impl_->options = options;
}
BrowserFetchTask::~BrowserFetchTask() = default;
bool BrowserFetchTask::poll(bool allow_start)
{
    if (impl_->finished) return true;
    if (!allow_start && !impl_->started) return false;
    impl_->started = true;
    if (impl_->url.find("slow-image") != std::string::npos && ++impl_->polls < 5) return false;
    impl_->response = browser_fetch_url(impl_->url, impl_->options);
    impl_->finished = true;
    return true;
}
bool BrowserFetchTask::active() const { return impl_->started && !impl_->finished; }
bool BrowserFetchTask::done() const { return impl_->finished; }
void BrowserFetchTask::cancel() { impl_->finished = true; impl_->response.cancelled = true; }
const BrowserFetchResult &BrowserFetchTask::result() const { return impl_->response; }
BrowserFetchResult BrowserFetchTask::take_result() { return std::move(impl_->response); }

bool browser_decode_image(const std::string &data, const std::string &, BrowserDecodedImage &image, std::string &)
{
    if (data != "image-fixture") return false;
    image.width = 32; image.height = 64;
    image.pixels.assign(32 * 64, XCOLORA{255, 255, 255, 255});
    return true;
}

extern "C" unsigned long long browser_http_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
extern "C" void browser_http_close_idle() {}
static unsigned long long cookie_generation = 0;
unsigned long long browser_cookie_generation() { return cookie_generation; }
std::string browser_document_cookie(const std::string &) { return {}; }
void browser_set_document_cookie(const std::string &, const std::string &) { ++cookie_generation; }

extern "C" void xapi_GetCurrentUser(BrowserUserInfo *user) { std::memset(user, 0, sizeof(*user)); }
extern "C" int xapi_parseJson(const char *, XJsonDocument *) { return XAPI_JSON_PARSE_SYNTAX_ERROR; }
extern "C" void xapi_freeJsonDocument(XJsonDocument *) {}
extern "C" XJsonValue *xapi_jsonObjectGet(const XJsonValue *, const char *) { return nullptr; }
extern "C" void xj380_reset_permission_prompts() {}
extern "C" void xapi_CreateWindow(HDLE *window, XWINDOW *) { *window = 1; }
extern "C" void xapi_SetWindowTitle(HDLE, WSTR) {}
extern "C" void xapi_CloseWindow(HDLE) {}
extern "C" void xapi_SetIcon(HDLE, WSTR) {}
extern "C" void xapi_GetWindowSize(HDLE, unsigned long long *width, unsigned long long *height)
{
    *width = BROWSER_WIDTH;
    *height = BROWSER_HEIGHT;
}
extern "C" void xapi_DrawRect(HDLE target, unsigned x1, unsigned y1, unsigned x2, unsigned y2,
                              unsigned color, bool)
{
    rectangles.push_back({target, x1, y1, x2 - x1, y2 - y1});
    if (throw_header_paint && color == 0x112233ff)
    {
        throw_header_paint = false;
        throw std::runtime_error("injected fixed background failure");
    }
    const XCOLORA pixel {static_cast<unsigned char>(color >> 24), static_cast<unsigned char>(color >> 16),
                        static_cast<unsigned char>(color >> 8), 255};
    for (unsigned y = y1; y <= y2 && y < canvas_height; ++y)
        for (unsigned x = x1; x <= x2 && x < canvas_width; ++x)
            framebuffer[y * canvas_width + x] = pixel;
}
extern "C" void xapi_DrawLine(HDLE, unsigned, unsigned, unsigned, unsigned, unsigned) {}
extern "C" void xapi_DrawText(HDLE, unsigned, unsigned, WSTR text, unsigned, unsigned)
{
    if (std::strstr(text, "marker")) ++marker_draws;
}
extern "C" void xapi_DrawSWText(HDLE, unsigned, unsigned, WSTR, unsigned) {}
#include "browser_text_api_stubs.h"
extern "C" unsigned long long xapi_CalcTextWidth(WSTR text, unsigned)
{
    ++text_measurements;
    unsigned long long width = 0;
    for (const auto *p = reinterpret_cast<const unsigned char *>(text); *p; ++p)
        if ((*p & 0xc0) != 0x80) width += 8;
    return width;
}
extern "C" void xapi_WriteBufferA(HDLE target, unsigned x, unsigned y, unsigned width, unsigned height,
                                  XCOLORA *pixels)
{
    writes.push_back({target, x, y, width, height});
    for (unsigned row = 0; row < height && y + row < canvas_height; ++row)
        for (unsigned column = 0; column < width && x + column < canvas_width; ++column)
            framebuffer[(y + row) * canvas_width + x + column] = pixels[row * width + column];
}
extern "C" void xapi_ReadBufferA(HDLE, unsigned x, unsigned y, unsigned width, unsigned height, XCOLORA *pixels)
{
    for (unsigned row = 0; row < height; ++row)
        for (unsigned column = 0; column < width; ++column)
            pixels[row * width + column] = x + column < canvas_width && y + row < canvas_height
                ? framebuffer[(y + row) * canvas_width + x + column] : XCOLORA {0, 0, 0, 255};
}
extern "C" long long xapi_BeginPaint(HDLE, unsigned, unsigned) { return 77; }
extern "C" void xapi_CancelPaint(HDLE, HDLE) {}
extern "C" void xapi_RefreshWindow(HDLE) {}
extern "C" void xapi_RefreshPartWindow(HDLE, unsigned, unsigned, unsigned, unsigned) {}
extern "C" void xapi_OutputSerial(WSTR message) { serial_messages.emplace_back(message); }
extern "C" void xapi_Sleep(unsigned long long) { std::this_thread::yield(); }
extern "C" void SetMsgPrcor(HDLE, MsgPrcor) {}
extern "C" XImeResult xapi_ImeSetContext(const XImeContext *context) { last_ime = *context; return 0; }
extern "C" XClipResult xapi_ClipboardAttach(XClipU64, XClipU32, XClipU32) { return 0; }
extern "C" XClipResult xapi_GetPasteInfo(XClipU64 paste, XClipInfo *info)
{
    const auto found = paste_fixtures.find(paste);
    if (found == paste_fixtures.end() || info == nullptr) return -1;
    *info = found->second.info;
    return 0;
}
extern "C" XClipResult xapi_ReadPaste(XClipU64 paste, XClipU32 format, void *buffer, XClipU64 capacity)
{
    const auto found = paste_fixtures.find(paste);
    if (found == paste_fixtures.end() || format != XCLIP_TEXT || found->second.text.size() > capacity) return -1;
    std::memcpy(buffer, found->second.text.data(), found->second.text.size());
    return static_cast<XClipResult>(found->second.text.size());
}
extern "C" XClipResult xapi_FinishPaste(XClipU64 paste, XClipU32)
{
    finished_pastes.push_back(paste);
    paste_fixtures.erase(paste);
    return 0;
}
extern "C" XClipResult xapi_ClipboardSetText(const char *text, XClipU64 bytes)
{
    clipboard_text.assign(text, bytes);
    return 0;
}

static void near(float actual, float expected)
{
    if (std::abs(actual - expected) > 0.02f)
        std::fprintf(stderr, "coordinate actual=%g expected=%g\n", actual, expected);
    assert(std::abs(actual - expected) <= 0.02f);
}

static litehtml::element::ptr hit(BrowserApp &app, int x, int y)
{
    litehtml::position::vector redraw;
    app.document_->on_mouse_over(x, y + app.scroll_y_, x, y, redraw);
    return std::const_pointer_cast<litehtml::element>(app.document_->get_over_element());
}

static void assert_header_pixel(BrowserApp &app)
{
    const auto pixel = framebuffer[(app.content_y() + 5) * canvas_width + app.content_x() + 5];
    if (pixel.Red != 0x11 || pixel.Green != 0x22 || pixel.Blue != 0x33)
        std::fprintf(stderr, "header pixel=%u,%u,%u contentY=%d scroll=%d\n",
                     pixel.Red, pixel.Green, pixel.Blue, app.content_y(), app.scroll_y_);
    assert(pixel.Red == 0x11 && pixel.Green == 0x22 && pixel.Blue == 0x33);
}

int main()
{
    BrowserApp app;
    app.window_ = 1; app.window_width_ = 614; app.window_height_ = 600;
    response_body = R"HTML(<html><head><style>
        html,body{margin:0;padding:0}body{background:#ddeeff}
        #header{position:fixed;left:0;top:0;width:100%;height:64px;background:#112233;z-index:50}
        #menu{position:absolute;left:520px;top:9px;width:44px;height:44px;padding:0;border:0;background:#abcdef}
        #skip{position:fixed;top:12px;left:24px;width:520px;height:20px;padding:12px 20px;
              border:2px solid red;margin:7px;z-index:100;background:red;transform:translateY(-160%)}
        #body{height:1500px}
        #mixed{position:absolute;left:100px;top:200px;width:80px;height:40px;padding:10px;
               border:2px solid black;margin:7px;transform:translate(calc(50% + 3px),calc(-25% - 2px)) translateX(5px)}
        #auto{position:fixed;width:20px;height:10px;transform:translate(11px,-9px)}
        #valid{position:absolute;left:0;top:300px;width:10px;height:10px;transform:translateX(12px);
               transform:translateX(99px) rotate(30deg)}
        #none{position:absolute;left:0;top:320px;width:10px;height:10px;transform:translateX(99px);transform:none}
        #flow{height:20px;transform:translateY(100px)}#sibling{height:10px}
    </style></head><body>
        <header id="header"><button id="menu" type="button">Menu</button></header>
        <a id="skip" href="#body">Skip</a><div id="mixed"></div><div id="valid"></div><div id="none"></div>
        <div id="flow"></div><div id="sibling"></div><div id="auto"></div><main id="body"></main>
        <script>var clicks=0;document.getElementById('menu').addEventListener('click',function(){clicks++})</script>
    </body></html>)HTML";
    app.navigate_to("https://fixed.test/"); app.load_current_url();
    assert(app.document_ && app.script_runtime_);
    auto root = app.document_->root();
    const auto menu = root->select_one("#menu"), skip = root->select_one("#skip");
    const auto mixed = root->select_one("#mixed"), automatic = root->select_one("#auto");
    const auto mixed_box = mixed->get_placement(), auto_box = automatic->get_placement();
    const auto skip_box = skip->get_placement();
    // Border-box references are 104x64; the margins do not participate.
    near(mixed_box.x, 179); near(mixed_box.y, 201);
    near(skip_box.y, 12 + 7 + 14 - 48 * 1.6f);
    near(root->select_one("#valid")->get_placement().x, 12);
    near(root->select_one("#none")->get_placement().x, 0);
    near(root->select_one("#flow")->get_placement().y, 0);
    near(root->select_one("#sibling")->get_placement().y, 20);
    for (unsigned pass = 0; pass < 6; ++pass)
    {
        app.document_->render(app.content_width(), litehtml::render_fixed_only);
        near(automatic->get_placement().x, auto_box.x); near(automatic->get_placement().y, auto_box.y);
        near(skip->get_placement().y, skip_box.y);
        app.document_->root_render()->render_positioned(litehtml::render_all);
        near(mixed->get_placement().x, mixed_box.x); near(mixed->get_placement().y, mixed_box.y);
        near(automatic->get_placement().x, auto_box.x); near(automatic->get_placement().y, auto_box.y);
    }
    for (int scroll : {0, 200})
    {
        app.scroll_y_ = scroll;
        app.render_content(); assert_header_pixel(app);
        auto target = hit(app, 541, 32);
        assert(target == menu || (target && target->parent() == menu));
        app.process_pointer_click(app.content_x() + 541, app.content_y() + 32);
        assert(!app.load_pending_);
    }
    assert(app.script_runtime_->evaluate("if(clicks!==2)throw Error('native fixed menu click count '+clicks)"));
    near(app.document_->fixed_draw_origin().x, 0); near(app.document_->fixed_draw_origin().y, 0);
    // The engine API also supports an embedding with a nonzero horizontal origin.
    litehtml::position clip(23, 41, 600, 500);
    app.container_.begin_draw(clip);
    app.document_->draw(1, 23, -159, &clip, 23, 41);
    app.container_.end_draw();
    const auto shifted = framebuffer[46 * canvas_width + 28];
    assert(shifted.Red == 0x11 && shifted.Green == 0x22 && shifted.Blue == 0x33);
    near(app.document_->fixed_draw_origin().x, 0); near(app.document_->fixed_draw_origin().y, 0);
    // A draw exception must not leak the temporary fixed viewport origin.
    throw_header_paint = true; app.render_content(); assert(!throw_header_paint);
    near(app.document_->fixed_draw_origin().x, 0); near(app.document_->fixed_draw_origin().y, 0);
    app.render_content(); assert_header_pixel(app);
    std::puts("fixed paint, native hit, translation border-box, repeated layout and exception restoration PASS");
}
