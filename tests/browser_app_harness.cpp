#include "browser_fetch.h"
#include "browser_image_decode.h"
#include "browser_platform.h"
#include "browser_events.h"
#include "browser_parser_memory.h"
#include <litehtml.h>
#include <litehtml/el_text.h>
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
enum class FetchAction { None, FindNext, Supersede, SupersedeQueuedCtrlL, Stop, Escape, EnqueueCharacter, Throw };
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
        if (action == FetchAction::Escape) g_app->enqueue_message(MSG_SPCHAR, 0, 128);
        if (action == FetchAction::EnqueueCharacter) g_app->enqueue_message(MSG_CHAR, 0, 'c');
        if (action == FetchAction::FindNext)
        {
            g_app->enqueue_message(MSG_LBUTTON, g_app->chrome_layout().find_next.x + 14, g_app->chrome_layout().find_next.y + 16);
            g_app->enqueue_message(MSG_SPCHAR, 0, BROWSER_KEY_F3);
        }
        if (action == FetchAction::Supersede || action == FetchAction::SupersedeQueuedCtrlL)
        {
            if (action == FetchAction::SupersedeQueuedCtrlL)
            {
                // Ctrl's keydown is already waiting behind the page barrier.
                g_app->enqueue_message(MSG_KEYDOWN, 0, 'l');
                g_app->enqueue_message(MSG_CHAR, 0, 'l');
                g_app->enqueue_message(MSG_KEYUP, 0, 'l');
                g_app->enqueue_message(MSG_KEYUP, 0, 134);
            }
            else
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
extern "C" void xapi_DrawRect(HDLE target, unsigned x1, unsigned y1, unsigned x2, unsigned y2, unsigned, bool)
{
    rectangles.push_back({target, x1, y1, x2 - x1, y2 - y1});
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
extern "C" void xapi_WriteBufferA(HDLE target, unsigned x, unsigned y, unsigned width, unsigned height, XCOLORA *pixels)
{
    writes.push_back({target, x, y, width, height});
    if (capture_image_pixels) uploaded_image_pixels.assign(pixels, pixels + static_cast<std::size_t>(width) * height);
}
extern "C" void xapi_ReadBufferA(HDLE, unsigned, unsigned, unsigned width, unsigned height, XCOLORA *pixels)
{
    std::fill(pixels, pixels + static_cast<std::size_t>(width) * height, image_background);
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

static void test_scripts(BrowserApp &app)
{
    BrowserScriptRuntime runtime;
    BrowserScriptHost host;
    std::string redirect;
    host.navigate = [&](const std::string &url, bool) { redirect = url; };
    auto document = litehtml::document::createFromString("<html><body></body></html>", &app.container_);
    runtime.attach(document, "https://example.test/dir/page", host);
    assert(runtime.evaluate("// document.write('comment');"));
    assert(runtime.evaluate("if(false){location.href='https://wrong.test/';}"));
    assert(redirect.empty());
    assert(runtime.evaluate("const words=['\\u4e2d','\\u6587','\\ud83d\\ude00'];document.write(words.join(''));"));
    assert(runtime.written_html() == "中文😀");
    // JavaScript effects before a ReferenceError are retained, per language semantics.
    assert(!runtime.evaluate("document.write('partial'); unknown();"));
    assert(runtime.written_html().find("partial") != std::string::npos);
    assert(runtime.evaluate("location.href='next';"));
    assert(redirect == "https://example.test/dir/next");

    for (const char *inert : {
             "<html><body><!-- <script>document.write('bad');</script> --></body></html>",
             "<html><body><textarea><script>document.write('bad');</script></textarea></body></html>",
             "<html><body><template><script>location.href='https://wrong.test/';</script></template></body></html>"})
    {
        BrowserFetchResult response;
        response.ok = true;
        response.content_type = "text/html";
        response.body = inert;
        const auto prepared = app.prepare_document_html(response);
        assert(prepared.script_blocks == 0);
    }
    const auto narrow = wrap_text_for_width("中文", 1);
    assert(narrow.size() == 2 && narrow[0] == "中" && narrow[1] == "文");
}

static void test_navigation_find_cache(BrowserApp &app)
{
    response_body = "<html><head><base href='/assets/'></head><body><p>cat cat</p>"
                    "<p style='display:none'>cat</p><div style='height:1200px'></div><p id='bottom'>cat cat</p></body></html>";
    app.navigate_to("https://example.test:8443/dir/page");
    app.load_current_url();
    assert(app.document_);
    assert(app.current_url_ == "https://example.test:8443/dir/page");
    assert(app.history_.back() == app.current_url_);
    assert(app.base_url_ == "https://example.test:8443/assets/");
    std::strcpy(app.find_input_, "cat");
    app.find_len_ = 3;
    app.update_find_matches();
    assert(app.find_match_count_ == 4);
    for (int i = 0; i < 6; ++i)
    {
        app.find_next(1);
        assert(app.find_match_index_ == i % 4);
        if (i % 4 >= 2) assert(app.scroll_y_ > 0);
    }
    const auto before_anchor = requests;
    app.navigate_to(app.current_url_ + "#bottom");
    assert(!app.load_pending_);
    assert(requests == before_anchor && app.scroll_y_ > 0);

    response_body = "<html><body>second version</body></html>";
    const auto before_reload = requests;
    app.reload_current();
    app.load_current_url();
    assert(requests == before_reload + 1);
    assert(app.page_text_.find("second version") != std::string::npos);
    assert(app.page_text_.find("cat") == std::string::npos);

    // The server supplies only an HTML meta declaration, not a transport charset.
    response_body = "<html><head><meta charset='gbk'></head><body>\xd6\xd0\xce\xc4</body></html>";
    app.navigate_to("https://example.test/chinese");
    app.load_current_url();
    assert(app.page_text_.find("中文") != std::string::npos);

    const auto published = app.current_url_;
    const auto history_count = app.history_.size();
    stop_on_fetch = true;
    g_app = &app;
    app.navigate_to("https://example.test/slow");
    app.load_current_url();
    assert(!app.loading_ && !app.load_pending_);
    assert(app.current_url_ == published && app.history_.size() == history_count);
    stop_on_fetch = false;
    g_app = nullptr;
}

static void test_clip(BrowserApp &app)
{
    app.container_.set_viewport(app.content_width(), app.content_height());
    // Reproduce the production draw clip setup, then call the actual callbacks.
    const litehtml::position clip(app.content_x(), app.content_y(), app.content_width(), app.content_height());
    app.container_.begin_draw(clip);
    rectangles.clear();
    app.container_.fill_rect(1, litehtml::position(20, 650, 100, 20), 0xffffffff);
    assert(rectangles.size() == 1 && rectangles.back().y == 650);
    app.container_.end_draw();
    app.container_.begin_draw(litehtml::position(10, 10, 30, 30));
    litehtml::font_description description;
    description.size = 16;
    const auto font = app.container_.create_font(description, nullptr, nullptr);
    writes.clear();
    text_draws.clear();
    app.container_.draw_text(1, "long text", font, {}, litehtml::position(-5, 15, 100, 20));
    assert(writes.empty() && text_draws.size() == 1);
    const auto &draw = text_draws.back();
    assert(draw.target == 1 && draw.x == -5 && draw.y == 28 && draw.text == "long text");
    assert(draw.style.unit == XTEXT_SIZE_EM_PIXELS && draw.style.anchor == XTEXT_ANCHOR_BASELINE);
    assert(draw.clipped && draw.clip.x == 10 && draw.clip.y == 10 && draw.clip.width == 30 && draw.clip.height == 30);
    app.container_.delete_font(font);
    for (const unsigned size : {8U, 16U, 31U})
    {
        description.size = static_cast<float>(size);
        description.family = "monospace";
        litehtml::font_metrics fm;
        const auto mono = app.container_.create_font(description, nullptr, &fm);
        assert(fm.ascent == static_cast<float>(size - 3) && fm.descent == 5.0f);
        assert(fm.height == static_cast<float>(size + 2) && fm.x_height == static_cast<float>(size / 2));
        assert(app.container_.text_width("AV", mono) == 14.0f);
        for (const char *text : {"Agyp", "中英Agyp", "AV"})
        {
            text_draws.clear();
            app.container_.draw_text(1, text, mono, {}, litehtml::position(-3, 11, 100, 20));
            assert(text_draws.size() == 1 && text_draws[0].text == text);
            assert(text_draws[0].x == -3 && text_draws[0].y == static_cast<int>(size + 8));
            assert(text_draws[0].style.font == XTEXT_FONT_MONO && text_draws[0].style.size == size);
        }
        app.container_.delete_font(mono);
    }
    app.container_.end_draw();
}


static void test_image_alpha(BrowserApp &app)
{
    capture_image_pixels = true;
    image_background = {20, 40, 60, 255};
    BrowserDecodedImage image;
    image.width = 3; image.height = 1;
    image.pixels = {{255, 0, 255, 0}, {200, 100, 50, 128}, {7, 8, 9, 255}};
    app.container_.blit_image(1, image, litehtml::position(10, 20, 3, 1), litehtml::position(0, 0, 100, 100));
    assert(uploaded_image_pixels.size() == 3);
    auto pixel = uploaded_image_pixels[0];
    assert(pixel.Red == 20 && pixel.Green == 40 && pixel.Blue == 60 && pixel.Alpha == 255);
    pixel = uploaded_image_pixels[1];
    assert(pixel.Red == 110 && pixel.Green == 70 && pixel.Blue == 55 && pixel.Alpha == 255);
    pixel = uploaded_image_pixels[2];
    assert(pixel.Red == 7 && pixel.Green == 8 && pixel.Blue == 9 && pixel.Alpha == 255);

    // Scaling and clipping must sample the original source rectangle, while
    // preserving untouched page pixels rather than exposing the desktop.
    app.container_.blit_image(1, image, litehtml::position(-2, 20, 6, 2), litehtml::position(0, 20, 3, 2));
    assert(uploaded_image_pixels.size() == 6 && writes.back().x == 0 && writes.back().width == 3);
    for (unsigned row = 0; row < 2; ++row)
    {
        assert(uploaded_image_pixels[row * 3].Red == 110 && uploaded_image_pixels[row * 3].Alpha == 255);
        assert(uploaded_image_pixels[row * 3 + 1].Red == 110);
        assert(uploaded_image_pixels[row * 3 + 2].Red == 7);
    }
    image_background = {20, 40, 60, 64};
    image.width = image.height = 1;
    image.pixels = {{200, 100, 50, 128}};
    app.container_.blit_image(1, image, litehtml::position(1, 1, 1, 1), litehtml::position(0, 0, 10, 10));
    pixel = uploaded_image_pixels[0];
    assert(pixel.Red == 164 && pixel.Green == 88 && pixel.Blue == 52 && pixel.Alpha == 160);
    image_background = {1, 2, 3, 0};
    app.container_.blit_image(1, image, litehtml::position(1, 1, 1, 1), litehtml::position(0, 0, 10, 10));
    pixel = uploaded_image_pixels[0];
    assert(pixel.Red == 200 && pixel.Green == 100 && pixel.Blue == 50 && pixel.Alpha == 128);
    image.pixels[0].Alpha = 0;
    writes.clear();
    app.container_.blit_image(1, image, litehtml::position(1, 1, 1, 1), litehtml::position(0, 0, 10, 10));
    assert(writes.empty());

    image_background = {20, 40, 60, 255};
    app.container_.begin_draw(litehtml::position(0, 0, 100, 100));
    app.container_.fill_rect(1, litehtml::position(1, 1, 2, 2), 0xc8643280);
    assert(uploaded_image_pixels.size() == 4 && uploaded_image_pixels[0].Red == 110 &&
           uploaded_image_pixels[0].Green == 70 && uploaded_image_pixels[0].Blue == 55 &&
           uploaded_image_pixels[0].Alpha == 255);
    writes.clear();
    app.container_.fill_rect(1, litehtml::position(1, 1, 2, 2), 0xff000000);
    assert(writes.empty());
    app.container_.end_draw();
    capture_image_pixels = false;
    image_background = {1, 2, 3, 255};
}

static void test_load_rollback(BrowserApp &app)
{
    g_app = &app;
    response_body = "<html><body><p>cat cat cat cat</p><div style='height:1000px'></div></body></html>";
    app.navigate_to("https://example.test/committed");
    app.load_current_url();
    std::strcpy(app.find_input_, "cat");
    app.find_len_ = 3;
    app.update_find_matches();
    app.find_next(1);
    // The old match count is nonzero while its vector is in LoadScope. Find
    // events pumped during fetch must not index the moved-from vector or DOM.
    fetch_action = FetchAction::FindNext;
    action_url = "https://example.test/find-during-load";
    app.navigate_to(action_url);
    app.load_current_url();
    assert(app.document_ && app.find_match_count_ == 4);

    for (const auto action : {FetchAction::Stop, FetchAction::Supersede, FetchAction::Throw})
    {
        // Start each abort case from a complete stable document.
        fetch_action = FetchAction::None;
        response_body = "<html><body>stable document</body></html>";
        app.navigate_to("https://example.test/stable");
        app.load_current_url();
        const auto old_document = app.document_;
        const auto old_address = app.current_url_;
        const auto old_text = app.page_text_;
        const auto old_history = app.history_;
        response_body = "<html><head><link rel='stylesheet' href='abort-style.css'></head><body>candidate</body></html>";
        fetch_action = action;
        action_url = "https://example.test/abort-style.css";
        app.navigate_to("https://example.test/candidate");
        app.load_current_url();
        assert(app.document_ == old_document && app.current_url_ == old_address);
        assert(app.page_text_ == old_text && app.history_ == old_history);
        assert(!app.loading_ && browser_parser_live_allocations() == 0);
        if (action == FetchAction::Supersede)
        {
            assert(app.load_pending_ && app.pending_url_ == successor_url);
            response_body = "<html><body>successor document</body></html>";
            app.load_current_url();
            assert(app.current_url_ == successor_url && app.page_text_.find("successor") != std::string::npos);
        }
        else assert(!app.load_pending_);
    }
    g_app = nullptr;
}

static void test_event_queue(BrowserApp &app)
{
    BrowserEventQueue queue;
    std::thread writer([&queue]() {
        for (unsigned i = 0; i < 10000; ++i)
            while (!queue.push({MSG_CHAR, i, 'a'})) std::this_thread::yield();
    });
    for (unsigned i = 0; i < 10000; ++i)
    {
        BrowserEvent event;
        while (!queue.pop(event)) std::this_thread::yield();
        assert(event.type == MSG_CHAR && event.high == i && event.low == 'a');
    }
    writer.join();
    app.focus_find(true);
    std::strcpy(app.find_input_, "");
    app.find_len_ = app.find_cursor_ = app.find_anchor_ = 0;
    std::thread producer([&app]() {
        for (unsigned i = 0; i < 100; ++i) app.enqueue_message(MSG_CHAR, 0, 'x');
    });
    producer.join();
    // No application state changes on the producer/message thread.
    assert(app.find_len_ == 0);
    app.drain_messages();
    assert(app.find_len_ == 100);
}

static void test_stop_after_page_load(BrowserApp &app)
{
    g_app = &app;
    response_body = "<html><body>committed page</body></html>";
    app.navigate_to("https://example.test/after-load");
    app.load_current_url();
    assert(!app.loading_ && !app.load_pending_);
    const auto document = app.document_;
    stop_on_fetch = true;
    const auto stopped = app.fetch_resource("https://example.test/lazy-image.svg");
    stop_on_fetch = false;
    assert(stopped.cancelled && app.cancelled_ && app.active_fetches_ == 0);
    assert(app.document_ == document && !app.command_enabled(BrowserCommand::Stop));
    const unsigned int before = requests;
    // Rendering the remainder of the stopped page must not start more requests.
    assert(app.fetch_resource("https://example.test/another-image.svg").cancelled);
    assert(requests == before);
    app.navigate_to("https://example.test/after-stop");
    app.load_current_url();
    assert(!app.cancelled_ && app.document_ && app.current_url_ == "https://example.test/after-stop");
    g_app = nullptr;
}

static BrowserFetchResult fixture_response(const std::string &url, const std::string &type, const std::string &body)
{
    BrowserFetchResult result;
    result.ok = true; result.status_code = 200; result.final_url = url;
    result.content_type = type; result.body = body;
    return result;
}

static void settle_resources(BrowserApp &app)
{
    for (unsigned int i = 0; i < 80 && app.resources_pending(); ++i)
    {
        app.drain_messages();
        app.pump_resources();
        if (app.need_redraw_) app.render();
    }
    assert(!app.resources_pending());
}

static void test_progressive_resources(BrowserApp &app)
{
    const std::string origin = "https://progress.test";
    g_app = &app;
    routed_responses.clear(); request_urls.clear();
    response_body = "<html><head><link rel='stylesheet' href='/critical.css'>"
                    "<script type='application/unsupported' src='/unsupported.js'></script>"
                    "<script defer src='/deferred.js' onload=\"document.body.setAttribute('data-deferred','loaded')\">"
                    "</script></head><body><p>first screen</p>"
                    "<img src='/slow-image.png' width='32' height='64'></body></html>";
    routed_responses[origin + "/critical.css"] = fixture_response(origin + "/critical.css", "text/css", "p{color:red}");
    routed_responses[origin + "/deferred.js"] = fixture_response(origin + "/deferred.js", "text/javascript",
        "document.write('<p>deferred literal</p>');");
    routed_responses[origin + "/slow-image.png"] = fixture_response(origin + "/slow-image.png", "image/png", "image-fixture");
    app.navigate_to(origin + "/page");
    app.load_current_url();
    assert(app.document_ && app.page_text_.find("first screen") != std::string::npos);
    assert(app.page_text_.find("deferred literal") == std::string::npos);
    assert(app.image_cache_.empty() || !app.find_cached_image(origin + "/slow-image.png"));
    assert(std::find(request_urls.begin(), request_urls.end(), origin + "/slow-image.png") == request_urls.end());
    assert(std::find(request_urls.begin(), request_urls.end(), origin + "/unsupported.js") == request_urls.end());
    assert(app.command_enabled(BrowserCommand::Stop));
    app.render(); // Initial paint is complete before the slow image request.
    settle_resources(app);
    assert(app.page_text_.find("deferred literal") != std::string::npos);
    assert(std::string(app.document_->root()->select_one("body")->get_attr("data-deferred", "")) == "loaded");
    const auto *image = app.find_cached_image(origin + "/slow-image.png");
    assert(image && !image->failed && image->image.width == 32 && image->image.height == 64);
    assert(!app.command_enabled(BrowserCommand::Stop));

    // An explicit fresh resource can be reused by another navigation, while a
    // manual reload still requests new bytes.
    auto cached = fixture_response(origin + "/cached.css", "text/css", "p{color:blue}");
    cached.cache_control = "public, max-age=300";
    cached.cache_age = 301;
    assert(resource_expiration(cached) == 0);
    cached.cache_age = 0;
    cached.cache_vary_star = true;
    assert(resource_expiration(cached) == 0);
    cached.cache_vary_star = false;
    app.store_cached_resource(origin + "/cached.css", cached);
    response_body = "<html><head><link rel='stylesheet' href='/cached.css'></head><body>cached page</body></html>";
    const auto before = request_urls.size();
    app.navigate_to(origin + "/next"); app.load_current_url(); settle_resources(app);
    assert(std::find(request_urls.begin() + before, request_urls.end(), origin + "/cached.css") == request_urls.end());
    app.reload_current(); app.load_current_url(); settle_resources(app);
    assert(std::find(request_urls.begin() + before, request_urls.end(), origin + "/cached.css") != request_urls.end());

    response_body = "<html><body>stop target<img src='/slow-image-two.png'></body></html>";
    app.navigate_to(origin + "/stop"); app.load_current_url(); app.render();
    assert(app.resources_pending());
    app.pump_resources(); // Start a real queue task before stopping.
    app.stop_loading();
    const auto stopped_requests = requests;
    for (unsigned int i = 0; i < 8; ++i) app.pump_resources();
    assert(requests == stopped_requests && !app.resources_pending());
    routed_responses.clear();
    g_app = nullptr;
}

static void test_cache_bounds()
{
    BrowserApp app;
    const std::size_t mib = 1024 * 1024;
    auto response = fixture_response("https://cache.test/a", "text/plain", std::string(4 * mib, 'a'));
    app.store_cached_resource("https://cache.test/a", response);
    response.body.assign(8 * mib, 'b');
    app.store_cached_resource("https://cache.test/b", response);
    response.body.assign(4 * mib, 'c');
    app.store_cached_resource("https://cache.test/c", response);
    response.body.assign(8 * mib, 'd');
    app.store_cached_resource("https://cache.test/a", response);
    std::size_t bytes = 0;
    for (const auto &entry : app.resource_cache_) bytes += entry.result.body.size();
    assert(bytes == 12 * mib && app.resource_cache_.size() == 2);
    assert(app.find_cached_resource("https://cache.test/a"));
    ++cookie_generation;
    assert(!app.find_cached_resource("https://cache.test/a"));
    // Replacing an entry is also valid when the source is the cache itself.
    app.store_cached_resource(app.resource_cache_.back().url, app.resource_cache_.back().result);
    response.body.assign(17 * mib, 'e');
    app.store_cached_resource("https://cache.test/a", response);
    assert(app.resource_cache_.size() == 1 && app.resource_cache_.front().url == "https://cache.test/c");

    response.body.clear(); response.status_code = 404;
    for (unsigned int i = 0; i < 130; ++i)
    {
        ++app.navigation_serial_;
        app.decode_image_resource("https://cache.test/missing-" + std::to_string(i), response);
    }
    assert(app.image_cache_.size() == 64 && app.image_sizes_.size() == 128);
}

static void test_modern_chrome()
{
    BrowserApp app;
    app.window_ = 1;
    const auto before = requests;
    app.render();
    assert(app.content_y() == 56 && !app.find_visible_ && app.input_len_ == 0 && requests == before);
    response_body = "<html><body><p>needle marker needle marker</p><div style='height:1000px'></div></body></html>";
    const std::string url = "https://modern.test/page";
    app.navigate_to(url); app.load_current_url();
    const auto document = app.document_;
    assert(document && app.page_secure_ && !app.page_failed_);
    assert(app.handle_scrollbar_click(app.scrollbar_x() + 6, app.window_height_ - 1));
    assert(app.scroll_y_ == app.scroll_content_height() - app.content_height());
    assert(app.handle_scrollbar_click(app.scrollbar_x() + 6, app.content_y()));
    assert(app.scroll_y_ == 0);
    const auto search = app.chrome_layout().search;
    app.process_pointer_click(search.x + 16, search.y + 16);
    assert(app.find_visible_ && app.input_mode_ == BrowserInputMode::Find);
    std::strcpy(app.find_input_, "needle");
    app.find_len_ = app.find_cursor_ = app.find_anchor_ = 6;
    app.update_find_matches();
    app.update_ime_context();
    assert(last_ime.control == 2 && last_ime.caret_x < app.chrome_layout().find_text.right());
    const auto next = app.chrome_layout().find_next;
    assert(app.command_at(next.x + 12, next.y + 12) == BrowserCommand::FindNext);
    app.process_pointer_click(next.x + 12, next.y + 12);
    assert(app.find_match_index_ == 0);
    app.execute_command(BrowserCommand::Menu);
    assert(!app.find_visible_ && app.popup_ == BrowserPopup::Menu);
    assert(last_ime.flags == 0);
    app.invalidate_all(); app.render();
    assert(app.chrome_canvas_.area() == app.chrome_layout().popup);
    const auto text = app.page_text_;
    marker_draws = 0;
    app.execute_command(BrowserCommand::ToggleTheme);
    app.render();
    assert(app.dark_theme_ && app.document_ == document && app.page_text_ == text && marker_draws == 0);
    app.focus_url(true);
    app.handle_message(MSG_KEYDOWN, 0, BROWSER_KEY_HOME);
    assert(app.input_cursor_ == 0 && app.input_anchor_ == 0);
    app.update_ime_context();
    assert(last_ime.control == 1 && last_ime.caret_x == app.chrome_layout().address_text.x + 3);
    app.execute_command(BrowserCommand::FocusFind);
    app.handle_message(MSG_SPCHAR, 0, 128);
    assert(!app.find_visible_ && app.input_mode_ == BrowserInputMode::None && last_ime.flags == 0);

    BrowserFetchResult failure;
    failure.error_code = -104; failure.attempts = 3; failure.error = "reset by peer";
    routed_responses["https://modern.test/failure"] = failure;
    app.navigate_to("https://modern.test/failure"); app.load_current_url(); app.render();
    assert(app.page_failed_ && !app.page_secure_ && app.failure_attempts_ == 3 && !app.failure_details_open_);
    app.execute_command(BrowserCommand::ErrorDetails);
    assert(app.failure_details_open_);
    app.execute_command(BrowserCommand::Back);
    app.load_current_url();
    assert(!app.page_failed_ && app.current_url_ == url && app.document_);
    app.update_retry_status(failure, {BrowserRetryStatus::Phase::Waiting, 2, 3, 2000});
    assert(app.notice_visible() && app.network_notice_.find("2/3") != std::string::npos);
    assert(app.notice_painted_ && app.notice_backdrop_.valid);
    const auto banner = app.chrome_layout().banner;
    app.network_notice_.clear();
    marker_draws = 0;
    writes.clear();
    app.invalidate_header();
    assert(app.continue_fetch());
    assert(!app.notice_painted_ && !app.notice_backdrop_.valid && marker_draws == 0);
    assert(std::any_of(writes.begin(), writes.end(), [banner](const auto &write) {
        return write.x == static_cast<unsigned>(banner.x) && write.y == static_cast<unsigned>(banner.y) &&
               write.width == static_cast<unsigned>(banner.w) && write.height == static_cast<unsigned>(banner.h);
    }));
    app.update_retry_status(failure, {BrowserRetryStatus::Phase::Waiting, 2, 3, 2000});
    app.execute_command(BrowserCommand::DismissNotice); app.render();
    assert(!app.notice_visible());
    app.update_retry_status(failure, {BrowserRetryStatus::Phase::Waiting, 2, 3, 1000});
    assert(!app.notice_visible());
    app.execute_command(BrowserCommand::Menu); app.render();
    assert(app.chrome_backdrop_.valid);
    app.navigate_to("https://queued.test/page");
    assert(!app.chrome_backdrop_.valid && app.page_host() == "queued.test" && last_ime.flags == 0);
    routed_responses.clear();

    BrowserApp resized;
    resized.window_ = 1;
    for (const auto size : {std::pair<int, int>{1, 1}, {120, 48}, {320, 240}, {640, 480}, {1024, 720}})
    {
        resized.handle_message(MSG_RESIZE, size.first, size.second);
        writes.clear(); rectangles.clear();
        resized.render();
        for (const auto &write : writes)
            assert(write.x + write.width <= static_cast<unsigned>(size.first) &&
                   write.y + write.height <= static_cast<unsigned>(size.second));
        for (const auto &rect : rectangles)
            assert(rect.x + rect.width < static_cast<unsigned>(size.first) &&
                   rect.y + rect.height < static_cast<unsigned>(size.second));
    }
    std::string address = "https://modern.test/";
    for (unsigned int i = 0; i < 800; ++i) address += "中文";
    text_measurements = 0;
    const auto view = browser_ui::input_view(address.c_str(), address.size(), address.size(), 200);
    assert(text_measurements < 64);
    assert(!view.text.empty() && view.first > 0 && view.caret <= 200);
    assert(ime_utf8_valid(view.text.c_str(), view.text.size() + 1));
    const auto av = browser_ui::input_view("AV", 2, 1, 100);
    assert(av.text == "AV" && av.caret == 5); // A advance8 + AV kerning-2 - ink_left1.
    assert(browser_ui::text_position("AV", 2) == 13);
    assert(browser_ui::text_position("A", 1) == 7);
    assert(text_positions.back().text == "A");
    browser_ui::Canvas canvas;
    canvas.begin({0, 0, 120, 40}, 0xffffffff);
    text_draws.clear();
    canvas.text_with_style({0, 0, 120, 40}, "AV", 0x000000ff,
                            browser_ui::text_style(24, XTEXT_SIZE_EM_PIXELS));
    canvas.present(1);
    assert(text_draws.size() == 1 && text_draws[0].style.unit == XTEXT_SIZE_EM_PIXELS);
    assert(text_draws[0].style.size == 24 && text_draws[0].style.anchor == XTEXT_ANCHOR_REFERENCE);
}


static void test_web_forms()
{
    BrowserApp app;
    app.window_ = 1;
    response_body = "<html><body><form action='/s?discard=1#results'>"
        "<input name='ie' type='hidden' value='utf-8'>"
        "<input id='kw' name='wd' placeholder='Search'>"
        "<input id='su' type='submit' value='Search'>"
        "<input name='disabled' disabled value='no'>"
        "</form></body></html>";
    const auto page = response_body;
    app.navigate_to("https://forms.test/"); app.load_current_url();
    assert(app.document_ && app.forms_.controls.size() == 4);
    auto input = app.document_->root()->select_one("#kw");
    const auto box = input->get_placement();
    assert(box.width > 50 && box.height >= 20);
    app.process_pointer_click(box.x + 5, app.content_y() + box.y + 5);
    assert(app.input_mode_ == BrowserInputMode::Page && last_ime.flags == XIME_CONTEXT_ENABLED);
    for (const auto *text : {"中", "文", "a"})
    {
        uint64_t packed = 0;
        std::memcpy(&packed, text, std::strlen(text));
        app.handle_message(MSG_CHAR, 0, packed);
    }
    assert(std::string(input->get_attr("value")) == "中文a");
    app.handle_message(MSG_SPCHAR, 0, '\b');
    assert(std::string(input->get_attr("value")) == "中文");
    app.handle_message(MSG_SPCHAR, 0, '\b');
    assert(std::string(input->get_attr("value")) == "中");
    uint64_t packed = 0;
    std::memcpy(&packed, "文", 3);
    app.handle_message(MSG_CHAR, 0, packed);
    app.render();
    app.handle_message(MSG_SPCHAR, 0, '\n');
    assert(app.load_pending_ && app.pending_url_ == "https://forms.test/s?ie=utf-8&wd=%E4%B8%AD%E6%96%87#results");
    response_body = "<html><body><a href='/article'>result</a><a href='/s?wd=x&pn=10'>next</a></body></html>";
    app.load_current_url();
    assert(app.document_ && app.history_index_ == 1);
    app.go_history(-1);
    response_body = page; app.load_current_url();
    assert(std::string(app.document_->root()->select_one("#kw")->get_attr("value")) == "中文");
    app.handle_message(MSG_SPCHAR, 0, '\t');
    assert(app.input_mode_ == BrowserInputMode::Page);
    app.handle_message(MSG_SPCHAR, 0, '\t');
    assert(app.forms_.controls[app.focused_form_].kind == browser_forms::Kind::Submit);
    app.handle_message(MSG_SPCHAR, 0, '\n');
    assert(app.load_pending_ && app.pending_url_.find("wd=%E4%B8%AD%E6%96%87") != std::string::npos);
}

static void offer_paste(XClipU64 paste, const XImeContext &context, const std::string &text)
{
    PasteFixture fixture;
    fixture.info.size = sizeof(fixture.info);
    fixture.info.version = XCLIP_ABI_VERSION;
    fixture.info.window = context.window;
    fixture.info.control = context.control;
    fixture.info.count = 1;
    fixture.info.entries[0].format = XCLIP_TEXT;
    fixture.info.entries[0].bytes = text.size();
    fixture.text = text;
    paste_fixtures[paste] = std::move(fixture);
}

static void type_scalars(BrowserApp &app, std::initializer_list<const char *> scalars)
{
    for (const auto *text : scalars)
    {
        uint64_t packed = 0;
        std::memcpy(&packed, text, std::strlen(text));
        app.handle_message(MSG_CHAR, 0, packed);
    }
}

static void test_form_rebuild_focus_and_clipboard()
{
    BrowserApp app;
    app.window_ = 1;
    response_body = "<html><body><form id='search' action='/s'>"
        "<input id='kw' name='wd' maxlength='4'>"
        "<input id='readonly' name='readonly' readonly value='locked'>"
        "<input id='limited' name='limited' maxlength='2'>"
        "<textarea id='notes' name='notes'></textarea></form></body></html>";
    app.navigate_to("https://rebuild.test/");
    app.load_current_url();
    auto query = app.document_->root()->select_one("#kw");
    const auto original_index = app.forms_.index_of(query);
    app.focus_form(static_cast<int>(original_index));
    type_scalars(app, {"中", "文"});
    app.page_cursor_ = 3;
    app.page_anchor_ = 6;
    app.update_ime_context();
    const auto old_context = last_ime;
    const auto key = app.forms_.controls[original_index].key;
    assert(old_context.flags == XIME_CONTEXT_ENABLED);
    // A deferred script/CSS rebuild can introduce an earlier control while
    // an IME composition or clipboard transfer still targets the old tree.
    assert(app.script_runtime_->evaluate("var added=document.createElement('input');added.id='inserted';"
        "added.name='new';added.value='server';document.getElementById('search').insertBefore(added,"
        "document.getElementById('kw'));"));
    offer_paste(1001, old_context, "stale clipboard");
    app.rebuild_resource_document(true);
    query = app.document_->root()->select_one("#kw");
    const auto rebuilt_index = app.forms_.index_of(query);
    assert(rebuilt_index == original_index + 1);
    assert(app.input_mode_ == BrowserInputMode::Page && app.focused_form_ == static_cast<int>(rebuilt_index));
    assert(app.forms_.controls[rebuilt_index].key == key);
    assert(app.forms_.controls[rebuilt_index].value == "中文");
    assert(app.forms_.controls[rebuilt_index].default_value.empty());
    assert(std::string(app.page_input_) == "中文" && app.page_len_ == 6);
    assert(app.page_cursor_ == 3 && app.page_anchor_ == 6);
    assert(std::string(query->get_attr("value")) == "中文");
    assert(last_ime.flags == XIME_CONTEXT_ENABLED && last_ime.control != old_context.control);
    const auto new_context = last_ime;
    app.handle_message(MSG_PASTE, 1001, old_context.control);
    assert(paste_fixtures.count(1001) == 0 && finished_pastes.back() == 1001);
    assert(app.forms_.controls[rebuilt_index].value == "中文" && std::string(app.page_input_) == "中文");
    offer_paste(1002, new_context, "测");
    app.handle_message(MSG_PASTE, 1002, new_context.control);
    assert(app.forms_.controls[rebuilt_index].value == "中测" && std::string(app.page_input_) == "中测");
    assert(paste_fixtures.count(1002) == 0 && finished_pastes.back() == 1002);

    const auto active_context = last_ime;
    offer_paste(1003, active_context, "removed field");
    query->parent()->removeChild(query);
    app.rebuild_resource_document(true);
    assert(app.focused_form_ == -1 && app.input_mode_ == BrowserInputMode::None && last_ime.flags == 0);
    assert(!app.document_->root()->select_one("#kw"));
    app.handle_message(MSG_PASTE, 1003, active_context.control);
    assert(paste_fixtures.count(1003) == 0 && finished_pastes.back() == 1003);
    assert(std::string(app.document_->root()->select_one("#inserted")->get_attr("value")) == "server");
    app.handle_message(MSG_CHAR, 0, 'x');
    assert(app.input_mode_ == BrowserInputMode::None);

    const auto readonly_element = app.document_->root()->select_one("#readonly");
    const auto readonly_index = app.forms_.index_of(readonly_element);
    app.focus_form(static_cast<int>(readonly_index), true);
    assert(app.input_mode_ == BrowserInputMode::Page && last_ime.flags == 0);
    type_scalars(app, {"改"});
    app.handle_message(MSG_SPCHAR, 0, '\b');
    assert(app.forms_.controls[readonly_index].value == "locked" && std::string(app.page_input_) == "locked");
    assert(app.page_len_ == 6 && app.page_cursor_ == 6 && app.page_anchor_ == 0);

    const auto limited_element = app.document_->root()->select_one("#limited");
    const auto limited_index = app.forms_.index_of(limited_element);
    app.focus_form(static_cast<int>(limited_index));
    type_scalars(app, {"中", "文"});
    const auto full_context = last_ime;
    type_scalars(app, {"a", "😀"});
    assert(app.forms_.controls[limited_index].value == "中文" && std::string(app.page_input_) == "中文");
    assert(app.page_len_ == 6 && app.page_cursor_ == 6 && app.page_anchor_ == 6);
    offer_paste(1004, full_context, "too long");
    app.handle_message(MSG_PASTE, 1004, full_context.control);
    assert(paste_fixtures.count(1004) == 0 && finished_pastes.back() == 1004);
    assert(app.forms_.controls[limited_index].value == "中文" && std::string(app.page_input_) == "中文");
    app.focus_form(static_cast<int>(limited_index), true);
    type_scalars(app, {"😀"});
    assert(app.forms_.controls[limited_index].value == "😀" && std::string(app.page_input_) == "😀");
    assert(app.page_len_ == 4 && app.page_cursor_ == 4 && app.page_anchor_ == 4);

    // A script can tighten maxlength and supply a different UTF-8 value.
    // Restoring native caret offsets during reflow must keep scalar boundaries.
    app.focus_form(static_cast<int>(limited_index), true);
    type_scalars(app, {"a", "b"});
    app.handle_message(MSG_KEYDOWN, 0, BROWSER_KEY_HOME);
    app.handle_message(MSG_KEYDOWN, 0, BROWSER_KEY_RIGHT);
    assert(app.page_cursor_ == 1 && app.page_anchor_ == 1);
    assert(app.script_runtime_->evaluate("document.getElementById('limited').setAttribute('maxlength','1');"
        "document.getElementById('limited').setAttribute('value','星');"));
    app.rebuild_resource_document(true);
    assert(app.input_mode_ == BrowserInputMode::Page && app.forms_.controls[app.focused_form_].value == "星");
    assert(std::string(app.page_input_) == "星" && app.page_len_ == 3);
    assert(ime_utf8_valid(std::string(app.page_input_, app.page_cursor_).c_str(), app.page_cursor_ + 1));
    assert(ime_utf8_valid(std::string(app.page_input_, app.page_anchor_).c_str(), app.page_anchor_ + 1));

    const auto textarea = app.document_->root()->select_one("#notes");
    const auto textarea_index = app.forms_.index_of(textarea);
    app.focus_form(static_cast<int>(textarea_index));
    offer_paste(1005, last_ime, "first\r\nsecond\tline");
    app.handle_message(MSG_PASTE, 1005, last_ime.control);
    assert(app.forms_.controls[textarea_index].value == "first\nsecond\tline");
    assert(std::string(app.page_input_) == app.forms_.controls[textarea_index].value);

    const auto finished = finished_pastes.size();
    const auto before_deferred_paste = app.forms_.controls[textarea_index].value;
    offer_paste(1006, last_ime, " retained while parser owns document");
    offer_paste(1007, last_ime, "");
    app.enqueue_message(MSG_PASTE, 1006, last_ime.control);
    app.enqueue_message(MSG_EDIT, XCLIP_EDIT_SELECT_ALL, 1007);
    app.drain_messages(true);
    assert(paste_fixtures.count(1006) == 1 && paste_fixtures.count(1007) == 1);
    assert(finished_pastes.size() == finished);
    assert(app.forms_.controls[textarea_index].value == before_deferred_paste);
    app.drain_messages();
    assert(paste_fixtures.empty() && finished_pastes.size() == finished + 2);
    assert(finished_pastes[finished] == 1006 && finished_pastes.back() == 1007);
    assert(app.forms_.controls[textarea_index].value == before_deferred_paste + " retained while parser owns document");
    assert(app.page_anchor_ == 0 && app.page_cursor_ == app.page_len_);
}

static void load_deferred_input_fixture(BrowserApp &app, const char *path, const char *initial = "")
{
    app.window_ = 1;
    app.window_width_ = 1024;
    app.window_height_ = 720;
    response_body = std::string("<!doctype html><html><head><meta charset='utf-8'><style>body{margin:0}") +
        "input{position:absolute;width:200px;height:36px}#word{left:20px;top:20px}"
        "#other{left:20px;top:80px}@media(max-width:700px){#word{left:320px}}"
        "button{position:absolute;left:20px;top:140px}</style></head><body>"
        "<form id='form' action='/submitted'><input id='word' name='word' value='" + initial +
        "'><input id='other' name='other'><input id='proof' name='proof' type='hidden' value='missing'>"
        "<button>Send</button></form><script>var inputTrace=[],submitCount=0;"
        "for(const id of ['word','other'])document.getElementById(id).addEventListener('input',"
        "function(){inputTrace.push(this.id+':'+this.value)});"
        "document.getElementById('form').addEventListener('submit',function(){submitCount++;"
        "document.getElementById('proof').value='module-live'});</script></body></html>";
    app.navigate_to(std::string("https://deferred.test/") + path);
    app.load_current_url();
    assert(app.document_ && app.script_runtime_ && app.input_mode_ == BrowserInputMode::None);
}

static litehtml::element::ptr deferred_input(BrowserApp &app, const char *id)
{
    auto input = app.document_->root()->select_one(std::string("#") + id);
    assert(input && app.forms_.index_of(input) < app.forms_.controls.size());
    return input;
}

static std::string deferred_value(BrowserApp &app, const char *id = "word")
{
    const auto input = deferred_input(app, id);
    return app.forms_.controls[app.forms_.index_of(input)].value;
}

static void enqueue_input_click(BrowserApp &app, const char *id = "word")
{
    const auto box = deferred_input(app, id)->get_placement();
    assert(box.width > 10 && box.height > 10);
    app.enqueue_message(MSG_LBUTTON, app.content_x() + box.x + 5, app.content_y() + box.y + 5 - app.scroll_y_);
}

static void enqueue_input_text(BrowserApp &app, const std::string &text)
{
    for (const unsigned char ch : text)
    {
        assert(ch >= 32 && ch < 127);
        app.enqueue_message(MSG_KEYDOWN, 0, ch);
        app.enqueue_message(MSG_CHAR, 0, ch);
        app.enqueue_message(MSG_KEYUP, 0, ch);
    }
}

static void test_deferred_input_click_and_submit()
{
    BrowserApp app;
    load_deferred_input_fixture(app, "click-submit", "中文");
    const auto document = app.document_;
    enqueue_input_click(app);
    enqueue_input_text(app, "s");
    g_app = &app;
    const auto response = app.fetch_resource("https://deferred.test/while-parsing.css");
    g_app = nullptr;
    assert(response.ok && app.input_mode_ == BrowserInputMode::None);
    assert(deferred_value(app) == "中文" && !app.load_pending_);
    enqueue_input_text(app, "tock2");
    app.enqueue_message(MSG_SPCHAR, 0, '\n');
    app.drain_messages(true);
    app.drain_messages(true);
    assert(app.document_ == document && deferred_value(app) == "中文" && !app.load_pending_);
    assert(app.script_runtime_->evaluate("if(inputTrace.length||submitCount)throw Error('DOM reentered from fetch input')"));
    app.drain_messages();
    assert(app.load_pending_ && deferred_value(app) == "中文stock2");
    assert(app.pending_url_.find("word=%E4%B8%AD%E6%96%87stock2") != std::string::npos);
    assert(app.pending_url_.find("proof=module-live") != std::string::npos);
    assert(app.script_runtime_->evaluate("if(submitCount!==1||inputTrace.length!==6)throw Error('deferred input/submit order')"));
}

static void test_deferred_input_focus_and_resize_order()
{
    BrowserApp app;
    load_deferred_input_fixture(app, "tab-modifiers");
    enqueue_input_click(app);
    enqueue_input_text(app, "a");
    app.drain_messages(true);
    app.enqueue_message(MSG_SPCHAR, 0, '\t');
    app.enqueue_message(MSG_KEYDOWN, 0, BROWSER_KEY_SHIFT);
    app.enqueue_message(MSG_SPCHAR, 0, '\t');
    app.enqueue_message(MSG_KEYUP, 0, BROWSER_KEY_SHIFT);
    enqueue_input_text(app, "b");
    for (const auto *scalar : {"中", "😀"})
    {
        uint64_t packed = 0;
        std::memcpy(&packed, scalar, std::strlen(scalar));
        app.enqueue_message(MSG_CHAR, 0, packed);
    }
    app.enqueue_message(MSG_SPCHAR, 0, '\t');
    app.enqueue_message(MSG_KEYDOWN, 0, 134);
    app.enqueue_message(MSG_CHAR, 0, 'x'); // Ctrl suppresses this character.
    app.enqueue_message(MSG_KEYUP, 0, 134);
    enqueue_input_text(app, "cd");
    app.drain_messages(true);
    assert(deferred_value(app).empty() && deferred_value(app, "other").empty());
    app.drain_messages();
    assert(deferred_value(app) == "ab中😀" && deferred_value(app, "other") == "cd");
    assert(!app.ctrl_down_ && !app.shift_down_);
    assert(app.script_runtime_->evaluate("if(inputTrace.join('|')!=='word:a|word:ab|word:ab中|word:ab中😀|other:c|other:cd')throw Error('Tab/modifier/scalar order')"));

    load_deferred_input_fixture(app, "resize-order");
    const auto wide_content_x = deferred_input(app, "word")->get_placement().x;
    enqueue_input_click(app); // Wide layout: input at x=20.
    enqueue_input_text(app, "a");
    app.enqueue_message(MSG_RESIZE, 614, 720);
    // The same input moves to x=320 only after the preceding resize.
    app.enqueue_message(MSG_LBUTTON, app.content_x() + 325, app.content_y() + 25);
    enqueue_input_text(app, "b");
    app.drain_messages(true);
    assert(app.window_width_ == 1024 && deferred_value(app).empty());
    app.drain_messages();
    assert(app.window_width_ == 614 && deferred_value(app) == "ab");
    // get_placement() exposes the content box, including the input's existing
    // border/padding offset. The media rule moves both boxes by exactly 300px.
    assert(std::abs(deferred_input(app, "word")->get_placement().x - wide_content_x - 300) < .1f);
}

static unsigned paste_finish_count(XClipU64 id)
{
    return static_cast<unsigned>(std::count(finished_pastes.begin(), finished_pastes.end(), id));
}

static void test_deferred_input_paste_ownership()
{
    BrowserApp app;
    load_deferred_input_fixture(app, "stale-control", "中文");
    app.focus_form(static_cast<int>(app.forms_.index_of(deferred_input(app, "word"))));
    const auto old_context = last_ime;
    offer_paste(2001, old_context, "must not retarget");
    offer_paste(2002, old_context, "");
    app.enqueue_message(MSG_PASTE, 2001, old_context.control);
    app.enqueue_message(MSG_EDIT, XCLIP_EDIT_SELECT_ALL, 2002);
    app.drain_messages(true);
    assert(paste_finish_count(2001) == 0 && paste_finish_count(2002) == 0);
    assert(app.script_runtime_->evaluate("const earlier=document.createElement('input');earlier.value='safe';"
        "document.getElementById('form').insertBefore(earlier,document.getElementById('word'))"));
    app.rebuild_resource_document(true);
    assert(last_ime.control != old_context.control);
    app.drain_messages();
    assert(paste_finish_count(2001) == 1 && paste_finish_count(2002) == 1);
    assert(deferred_value(app) == "中文");
    assert(app.page_cursor_ == app.page_anchor_);

    const auto old_document = app.document_; // Keep it alive: identity, not expiry, must reject the batch.
    offer_paste(2003, last_ime, "old document");
    app.enqueue_message(MSG_PASTE, 2003, last_ime.control);
    enqueue_input_text(app, "old");
    app.drain_messages(true);
    assert(paste_finish_count(2003) == 0);
    load_deferred_input_fixture(app, "new-document", "fresh");
    assert(app.document_ != old_document);
    app.focus_form(static_cast<int>(app.forms_.index_of(deferred_input(app, "word"))));
    app.drain_messages();
    assert(deferred_value(app) == "fresh" && paste_finish_count(2003) == 1);

    {
        BrowserApp discarded;
        load_deferred_input_fixture(discarded, "destructor");
        discarded.focus_form(static_cast<int>(discarded.forms_.index_of(deferred_input(discarded, "word"))));
        offer_paste(2004, last_ime, "abandoned paste");
        offer_paste(2005, last_ime, "");
        discarded.enqueue_message(MSG_PASTE, 2004, last_ime.control);
        discarded.enqueue_message(MSG_EDIT, XCLIP_EDIT_SELECT_ALL, 2005);
        discarded.drain_messages(true);
        assert(paste_finish_count(2004) == 0 && paste_finish_count(2005) == 0);
    }
    assert(paste_finish_count(2004) == 1 && paste_finish_count(2005) == 1);
    assert(paste_fixtures.empty());
}

static void test_deferred_input_stop_and_nested_fetch()
{
    for (const auto action : {FetchAction::Stop, FetchAction::Escape})
    {
        BrowserApp app;
        load_deferred_input_fixture(app, action == FetchAction::Stop ? "stop" : "escape");
        const auto document = app.document_;
        enqueue_input_click(app);
        enqueue_input_text(app, "st");
        app.drain_messages(true);
        g_app = &app;
        fetch_action = action;
        action_url = "https://deferred.test/cancel-resource.css";
        // Escape cancels foreground document loading; an unrelated background
        // resource must leave the key available to the page's own handlers.
        if (action == FetchAction::Escape) app.loading_ = true;
        const auto response = app.fetch_resource(action_url);
        if (action == FetchAction::Escape) app.loading_ = false;
        g_app = nullptr;
        assert(response.cancelled && app.cancelled_ && app.document_ == document);
        assert(deferred_value(app).empty());
        app.drain_messages();
        assert(deferred_value(app) == "st"); // Stop retains the same document's pending input.
    }

    {
        BrowserApp app;
        load_deferred_input_fixture(app, "background-escape");
        assert(app.script_runtime_->evaluate("var escapeCount=0;document.addEventListener('keydown',event=>{"
            "if(event.key==='Escape')escapeCount++})"));
        enqueue_input_click(app);
        enqueue_input_text(app, "st");
        app.drain_messages(true);
        g_app = &app;
        fetch_action = FetchAction::Escape;
        action_url = "https://deferred.test/background-resource.css";
        const auto response = app.fetch_resource(action_url);
        g_app = nullptr;
        assert(response.ok && !response.cancelled && !app.cancelled_);
        assert(deferred_value(app).empty());
        assert(app.script_runtime_->evaluate("if(escapeCount)throw Error('background Escape reentered DOM')"));
        app.drain_messages();
        assert(deferred_value(app) == "st");
        assert(app.script_runtime_->evaluate("if(escapeCount!==1)throw Error('background Escape did not reach page')"));
    }

    BrowserApp app;
    load_deferred_input_fixture(app, "nested-fetch");
    assert(app.script_runtime_->evaluate("document.getElementById('word').addEventListener('input',function(){"
        "if(this.value==='a'){const request=new XMLHttpRequest();request.open('GET','/nested-resource',false);"
        "request.send();if(request.status!==200)throw Error('nested request failed')}})"));
    enqueue_input_click(app);
    enqueue_input_text(app, "ab");
    app.drain_messages(true);
    g_app = &app;
    fetch_action = FetchAction::EnqueueCharacter;
    action_url = "https://deferred.test/nested-resource";
    app.drain_messages();
    g_app = nullptr;
    assert(fetch_action == FetchAction::None && deferred_value(app) == "abc");
    assert(app.script_runtime_->evaluate("if(inputTrace.join('|')!=='word:a|word:ab|word:abc')throw Error('nested fetch reordered deferred input')"));
}

static void test_deferred_input_url_interrupt()
{
    for (const auto action : {FetchAction::Supersede, FetchAction::SupersedeQueuedCtrlL})
    {
        BrowserApp app;
        load_deferred_input_fixture(app, action == FetchAction::Supersede ? "interrupt-click" : "interrupt-chord");
        const auto old_document = app.document_;
        enqueue_input_click(app);
        enqueue_input_text(app, "old");
        if (action == FetchAction::SupersedeQueuedCtrlL) app.enqueue_message(MSG_KEYDOWN, 0, 134);
        app.drain_messages(true);
        assert(app.input_mode_ == BrowserInputMode::None && deferred_value(app).empty() && !app.ctrl_down_);
        g_app = &app;
        fetch_action = action;
        action_url = "https://deferred.test/interrupt-resource.css";
        const auto response = app.fetch_resource(action_url);
        g_app = nullptr;
        assert(response.cancelled && app.load_pending_ && app.pending_url_ == successor_url);
        assert(app.document_ == old_document && deferred_value(app).empty());
        assert(std::string(app.url_input_) == successor_url && !app.ctrl_down_);
        assert(app.script_runtime_->evaluate("if(inputTrace.length)throw Error('URL interrupt replayed old page input')"));
        app.drain_messages();
        assert(deferred_value(app).empty() && app.pending_url_ == successor_url);
        response_body = "<!doctype html><html><body><form><input id='word' value='fresh'></form></body></html>";
        app.load_current_url();
        app.drain_messages();
        assert(app.current_url_ == successor_url && app.document_ != old_document);
        assert(deferred_value(app) == "fresh" && std::string(app.url_input_) == successor_url);
    }

    // A first load has no committed DOM. A queued resize must not prevent
    // address-bar input from superseding its IO, and must survive that abort.
    BrowserApp app;
    app.window_ = 1;
    app.navigate_to("https://deferred.test/first-load");
    assert(!app.document_);
    app.enqueue_message(MSG_RESIZE, 614, 640);
    app.drain_messages(true);
    assert(app.window_width_ == 1024 && !app.document_);
    response_body = "<!doctype html><html><body>superseded response</body></html>";
    g_app = &app;
    fetch_action = FetchAction::Supersede;
    action_url = "https://deferred.test/first-load";
    app.load_current_url();
    g_app = nullptr;
    assert(fetch_action == FetchAction::None && !app.document_ && !app.loading_);
    assert(app.load_pending_ && app.pending_url_ == successor_url && std::string(app.url_input_) == successor_url);
    app.drain_messages();
    assert(app.window_width_ == 614 && app.window_height_ == 640);
    assert(!app.document_ && app.load_pending_ && app.pending_url_ == successor_url);
    response_body = "<!doctype html><html><body>first committed successor</body></html>";
    app.load_current_url();
    app.drain_messages();
    assert(app.current_url_ == successor_url && app.document_ && !app.load_pending_);
    assert(app.window_width_ == 614 && app.window_height_ == 640);
    assert(app.page_text_.find("first committed successor") != std::string::npos);
}

static void test_deferred_input_capacity()
{
    BrowserApp app;
    load_deferred_input_fixture(app, "capacity");
    app.focus_form(static_cast<int>(app.forms_.index_of(deferred_input(app, "word"))));
    std::string expected;
    for (unsigned index = 0; index < 2048; ++index) expected += static_cast<char>('a' + index % 26);
    std::atomic<unsigned> produced {0};
    std::thread producer([&]
    {
        for (unsigned index = 0; index < expected.size(); ++index)
        {
            app.enqueue_message(MSG_CHAR, 0, static_cast<unsigned char>(expected[index]));
            produced.store(index + 1, std::memory_order_release);
        }
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (produced.load(std::memory_order_acquire) < 1200 && std::chrono::steady_clock::now() < deadline)
    {
        app.drain_messages(true);
        std::this_thread::yield();
    }
    // More than the deferred capacity fits only because the original SPSC
    // retains its backlog. The producer may wait; no keyboard event is expendable.
    assert(produced.load(std::memory_order_acquire) >= 1200 && deferred_value(app).empty());
    while (produced.load(std::memory_order_acquire) != expected.size()) app.drain_messages();
    producer.join();
    for (unsigned turn = 0; turn < 16; ++turn) app.drain_messages();
    assert(deferred_value(app) == expected);
    assert(app.script_runtime_->evaluate("if(inputTrace.length!==2048)throw Error('bounded queues dropped input')"));
}

static void test_script_native_submission()
{
    BrowserApp app;
    app.window_ = 1;
    response_body = "<html><body><form id='form' action='/send'>"
        "<input disabled name='disabled' value='no'><input id='query' name='original' value='ok'>"
        "<button name='submitter' value='wrong' formaction='/wrong'>Send</button></form>"
        "<script>var extra=document.createElement('input');extra.type='hidden';extra.name='added';"
        "extra.value='中文';document.getElementById('form').appendChild(extra);"
        "document.getElementById('query').focus();document.getElementById('form').submit();</script></body></html>";
    app.navigate_to("https://submit.test/");
    app.load_current_url();
    assert(app.input_mode_ == BrowserInputMode::Page);
    assert(app.script_navigation_ == "https://submit.test/send?original=ok&added=%E4%B8%AD%E6%96%87");
    app.pump_resources();
    assert(app.load_pending_ && app.pending_url_ == "https://submit.test/send?original=ok&added=%E4%B8%AD%E6%96%87");
}

static void test_dynamic_script_queue()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear(); request_urls.clear();
    response_body = "<html><body><p id='state'>waiting</p><script>"
        "var chunk=document.createElement('script');document.body.appendChild(chunk);"
        "chunk.src='/chunk.js';chunk.onload=function(){document.getElementById('state').textContent=window.chunkValue};"
        "</script></body></html>";
    const std::string url = "https://modules.test/chunk.js";
    routed_responses[url] = fixture_response(url, "text/javascript",
        "/*" + std::string(300 * 1024, 'x') + "*/window.chunkValue='模块完成';");
    app.navigate_to("https://modules.test/");
    app.load_current_url();
    assert(app.dynamic_scripts_.size() == 1); // append before src assignment is not two executions.
    assert(std::find(request_urls.begin(), request_urls.end(), url) == request_urls.end());
    assert(app.resources_pending()); // Inserting the script queues IO and never fetches inside the VM.
    settle_resources(app);
    assert(std::count(request_urls.begin(), request_urls.end(), url) == 1);
    assert(app.page_text_.find("模块完成") != std::string::npos);
}

static void test_async_script_lifecycle()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear(); request_urls.clear();
    const std::string origin = "https://lifecycle.test";
    response_body = "<html><body><script async src='/slow-image-async.js'></script>"
        "<script defer src='/defer.js'></script></body></html>";
    routed_responses[origin + "/slow-image-async.js"] = fixture_response(origin + "/slow-image-async.js", "text/javascript",
        "document.body.setAttribute('data-async','done');");
    routed_responses[origin + "/defer.js"] = fixture_response(origin + "/defer.js", "text/javascript",
        "document.addEventListener('DOMContentLoaded',()=>document.body.setAttribute('data-ready','done'));");
    app.navigate_to(origin + "/first"); app.load_current_url(); app.pump_resources();
    auto body = app.document_->root()->select_one("body");
    assert(app.script_dom_ready_ && !app.script_load_ready_ && app.resources_pending());
    assert(std::string(body->get_attr("data-ready", "")) == "done" && !body->get_attr("data-async"));
    settle_resources(app);
    assert(app.script_load_ready_ && std::string(body->get_attr("data-async", "")) == "done");

    response_body = "<html><body><script defer src='/slow-image-defer.js'></script>"
        "<script async src='/fast.js'></script></body></html>";
    routed_responses[origin + "/slow-image-defer.js"] = fixture_response(origin + "/slow-image-defer.js", "text/javascript", "void 0;");
    routed_responses[origin + "/fast.js"] = fixture_response(origin + "/fast.js", "text/javascript",
        "document.body.setAttribute('data-fast','done');");
    app.navigate_to(origin + "/second"); app.load_current_url(); app.pump_resources();
    body = app.document_->root()->select_one("body");
    assert(!app.script_dom_ready_ && std::string(body->get_attr("data-fast", "")) == "done");
    settle_resources(app);
    assert(app.script_dom_ready_ && app.script_load_ready_);
}

static void test_removed_script_load_handlers()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear(); request_urls.clear();
    const std::string origin = "https://script-lifetime.test";
    response_body = "<html><body><script>"
        "(function(){var script=document.createElement('script');script.src='/first.js';"
        "document.body.appendChild(script)})();</script></body></html>";
    routed_responses[origin + "/first.js"] = fixture_response(origin + "/first.js", "text/javascript",
        "(function(){var script=document.currentScript;script.remove();script.onload=function(){"
        "document.body.setAttribute('data-first-load','done');this.onload=null;"
        "this.src='/never.js';document.body.appendChild(this);"
        "var next=document.createElement('script');next.src='/second.js';document.body.appendChild(next)}})();");
    routed_responses[origin + "/second.js"] = fixture_response(origin + "/second.js", "text/javascript",
        "(function(){var script=document.currentScript;script.remove();script.onload=function(){"
        "document.body.setAttribute('data-second-load','done')}})();");
    app.navigate_to(origin + "/"); app.load_current_url();
    settle_resources(app);
    const auto body = app.document_->root()->select_one("body");
    assert(std::string(body->get_attr("data-first-load", "")) == "done");
    assert(std::string(body->get_attr("data-second-load", "")) == "done");
    assert(std::count(request_urls.begin(), request_urls.end(), origin + "/first.js") == 1);
    assert(std::count(request_urls.begin(), request_urls.end(), origin + "/second.js") == 1);
    // An already started script stays inert when it is moved or its src changes.
    assert(std::count(request_urls.begin(), request_urls.end(), origin + "/never.js") == 0);
    assert(app.dynamic_scripts_.empty() && app.script_load_ready_);
}

static void test_download_controls()
{
    BrowserApp app;
    app.window_ = 1;
    const std::string origin = "https://download.test";
    response_body = "<html><body><a id='link' download='report.csv' href='/export' "
                    "style='display:block;width:160px;height:32px'><span>Export</span></a>"
                    "<a id='normal' href='/notes' style='display:block;width:160px;height:32px'>Notes</a>"
                    "<a id='inline' download='inline.bin' href='data:application/octet-stream;base64,YQBi'>Data</a>"
                    "</body></html>";
    app.navigate_to(origin + "/page");
    app.load_current_url();
    auto click = [&](const char *id, unsigned type) {
        const auto element = app.document_->root()->select_one(id);
        const auto box = element->get_placement();
        app.handle_message(type, app.content_x() + box.x + 3, app.content_y() + box.y + 3);
    };
    click("#link", MSG_LBUTTON);
    assert(app.load_pending_ && app.pending_download_ && app.pending_filename_ == "report.csv" &&
           app.pending_url_ == origin + "/export");
    app.navigate_to(origin + "/page");
    app.load_current_url();
    click("#normal", MSG_RBUTTON);
    assert(app.pending_download_ && app.pending_url_ == origin + "/notes");
    app.navigate_to(origin + "/page");
    app.load_current_url();
    const auto original = app.document_;
    const auto count = app.history_.size();
    const auto image = origin + "/slow-image.png";
    routed_responses[image] = fixture_response(image, "image/png", "image-fixture");
    assert(app.enqueue_resource(image, BrowserImage));
    app.pump_resources();
    assert(app.resource_jobs_.active());
    click("#inline", MSG_LBUTTON);
    assert(app.pending_download_ && app.pending_filename_ == "inline.bin");
    app.enqueue_message(MSG_SPCHAR, 0, 128);
    app.load_current_url();
    assert(app.download_state_ == DownloadState::Cancelled && app.document_ == original &&
           app.history_.size() == count && app.current_url_ == origin + "/page");
    assert(app.notice_visible() && !app.control_rect(BrowserCommand::DismissNotice).empty());
    app.execute_command(BrowserCommand::DismissNotice);
    assert(!app.notice_visible() && app.download_state_ == DownloadState::None);
    settle_resources(app);
    assert(app.find_cached_image(image) && !app.find_cached_image(image)->failed);
    routed_responses.erase(image);
    app.handle_message(MSG_KEYDOWN, 0, 134);
    app.handle_message(MSG_KEYDOWN, 0, 's');
    assert(app.pending_download_ && app.pending_url_ == app.current_url_);
    app.navigate_to(origin + "/ordinary");
    assert(!app.pending_download_ && app.pending_filename_.empty());
}

static void test_native_mouse_gesture()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear(); request_urls.clear();
    const std::string origin = "https://mouse.test";
    const std::string link = "<html><body><a id='link' href='/wrong' "
        "style='display:block;width:140px;height:30px'>Result</a><script>"
        "var link=document.getElementById('link');var gesture=[];";
    auto click = [&] {
        const auto element = app.document_->root()->select_one("#link");
        const auto box = element->get_placement();
        assert(box.width > 10 && box.height > 10);
        app.process_pointer_click(app.content_x() + box.x + 5, app.content_y() + box.y + 5);
    };
    response_body = link +
        "link.addEventListener('mousedown',function(event){"
        "if(event.button===0&&event.which===1&&event.buttons===1&&event.isTrusted){"
        "gesture.push('down');this.href='/correct'}});"
        "link.addEventListener('mouseup',function(event){"
        "if(event.button===0&&event.which===1&&event.buttons===0)gesture.push('up')});"
        "link.addEventListener('click',function(event){"
        "gesture.push('click');"
        "if(gesture.join(',')!=='down,up,click'||event.which!==1)event.preventDefault()});"
        "</script></body></html>";
    app.navigate_to(origin + "/first"); app.load_current_url();
    click();
    assert(app.load_pending_ && app.pending_url_ == origin + "/correct");

    response_body = link +
        "link.addEventListener('mousedown',function(){this.remove()});"
        "link.addEventListener('mouseup',function(){"
        "document.body.setAttribute('data-stale-up','wrong')});"
        "</script></body></html>";
    app.navigate_to(origin + "/removed"); app.load_current_url();
    click();
    assert(!app.load_pending_ && !app.document_->root()->select_one("#link"));
    assert(!app.document_->root()->select_one("body")->get_attr("data-stale-up"));

    response_body = link +
        "link.addEventListener('mousedown',function(){location.href='/early'});"
        "</script></body></html>";
    app.navigate_to(origin + "/redirect"); app.load_current_url();
    click();
    assert(app.load_pending_ && app.pending_url_ == origin + "/early");
}

static void test_flex_out_of_flow()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear();
    response_body = "<!doctype html><html><head><style>body{margin:0}"
        "#hero{position:relative;display:flex;width:400px;height:180px}"
        "#background{position:absolute;left:0;top:0;width:100%;height:100%;z-index:-1}"
        "#content{display:flex;align-items:center;width:100%}"
        "#bottom{position:absolute;left:0;bottom:0;width:100%;height:20px}"
        "#fixed{position:fixed;left:0;top:0;width:2000px;height:10px}"
        "#hidden{display:none;width:9000px;height:9000px}"
        "</style></head><body><section id='hero'><div id='background'></div>"
        "<div id='content'><p id='intro'>Visible server-rendered content</p></div>"
        "<div id='bottom'>Bottom caption</div><div id='fixed'></div><div id='hidden'></div></section></body></html>";
    app.navigate_to("https://layout.test/hero");
    app.load_current_url();
    auto box = [&](const char *selector) {
        const auto node = app.document_->root()->select_one(selector);
        assert(node);
        return node->get_placement();
    };
    const auto hero = box("#hero"), content = box("#content"), intro = box("#intro");
    // Positioned decoration and hidden children must not push the real text
    // outside the flex container. Flex boxes also expose their actual geometry.
    assert(hero.width == 400 && hero.height == 180);
    assert(content.x == hero.x && content.width == hero.width);
    assert(intro.x >= hero.x && intro.right() <= hero.right());
    assert(intro.y >= hero.y && intro.bottom() <= hero.bottom());
    assert(box("#background").width == 400 && box("#background").height == 180);
    assert(box("#bottom").y == hero.bottom() - 20);

    response_body = "<!doctype html><html><head><style>body{margin:0}"
        "#row{position:relative;display:flex;justify-content:space-between;width:300px;height:40px}"
        "#one{width:80px}#two{width:120px}"
        "#overlay{position:absolute;left:0;top:0;width:1200px;height:10px;order:-1}"
        "#floating{position:fixed;left:0;top:0;width:1600px;height:10px;order:5}"
        "</style></head><body><div id='row'><div id='overlay'></div><div id='one'>One</div>"
        "<div id='two'>Two</div><div id='floating'></div></div></body></html>";
    app.navigate_to("https://layout.test/row");
    app.load_current_url();
    assert(box("#one").x == 0 && box("#two").x == 180);
    assert(box("#one").width == 80 && box("#two").width == 120);
}

static void test_inline_vector_with_full_transfer_queue()
{
    BrowserApp app;
    app.document_serial_ = app.navigation_serial_ = 1;
    app.reset_resource_jobs();
    for (unsigned i = 0; i < 64; ++i)
        assert(app.enqueue_resource("https://queue.test/script-" + std::to_string(i), BrowserScript));
    assert(!app.resource_jobs_.enqueue("https://queue.test/full", BrowserImage));
    // The decoder fixture represents a successful local rasterization. Actual
    // SVG pixels and live colors are checked separately with the real decoder.
    const std::string uri = "data:image/svg+xml,image-fixture";
    const unsigned before = requests;
    const auto *image = app.load_image_resource(uri);
    assert(image && image->width == 32 && image->height == 64);
    assert(!app.resource_jobs_.find(uri) && requests == before);
    assert(app.load_image_resource(uri) == image);
}

static void test_indefinite_percentage_image_height()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear();
    const std::string origin = "https://sizing.test";
    routed_responses[origin + "/poster.png"] = fixture_response(origin + "/poster.png", "image/png", "image-fixture");
    auto box = [&](const char *selector) {
        const auto node = app.document_->root()->select_one(selector);
        assert(node);
        return node->get_placement();
    };
    for (const std::string height : {"", "height:150px;", "min-height:600px;"})
    {
        response_body = "<!doctype html><html><head><style>body{margin:0}#media{width:200px;" + height +
            "}img{display:block;width:100%;height:100%}</style></head><body>"
            "<div id='media'><img id='poster' src='/poster.png'></div><p id='after'>After image</p></body></html>";
        app.navigate_to(origin + "/plain-" + std::to_string(height.size()));
        app.load_current_url();
        settle_resources(app);
        const auto image = box("#poster");
        assert(image.width == 200);
        // The decoder fixture has a 1:2 intrinsic ratio. An unresolved height
        // percentage acts as auto; a definite parent height still resolves it.
        assert(image.height == (height == "height:150px;" ? 150 : 400));
        assert(box("#after").y >= box("#media").bottom());
    }
    response_body = "<!doctype html><html><head><style>body{margin:0}"
        "#shell{display:flex;flex-direction:column;width:200px;min-height:200px}"
        "main{flex:1;min-width:0}article{display:flex;flex-direction:column}"
        "#media{display:flex}img{display:block;width:100%;height:100%}"
        "#caption{padding:28px}footer{height:20px;flex-shrink:0}"
        "</style></head><body><div id='shell'><main id='main'><section id='section'><article>"
        "<div id='media'><img id='poster' src='/poster.png'></div><div id='caption'>Caption</div>"
        "</article></section></main><footer id='footer'>Footer</footer></div></body></html>";
    app.navigate_to(origin + "/column");
    app.load_current_url();
    settle_resources(app);
    assert(box("#poster").width == 200 && box("#poster").height == 400);
    assert(box("#main").bottom() >= box("#section").bottom());
    assert(box("#footer").y >= box("#caption").bottom());
}

static void test_logical_spacing()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear();
    auto load_css = [&](const std::string &css) {
        response_body = "<!doctype html><html><head><style>body{margin:0}"
            "#parent{width:400px;padding:0}#box{width:100px;height:20px}" + css +
            "</style></head><body><div id='parent'><div id='box'>Content</div></div></body></html>";
        app.navigate_to("https://logical.test/" + std::to_string(css.size()));
        app.load_current_url();
        return app.document_->root()->select_one("#box");
    };
    auto value = [](const litehtml::css_length &length) { return length.calc_percent(400); };
    auto node = load_css("#box{padding-block:10px 20px;padding-inline:12px 14px}");
    auto padding = node->css().get_padding();
    assert(value(padding.top) == 10 && value(padding.bottom) == 20);
    assert(value(padding.left) == 12 && value(padding.right) == 14);
    assert(node->get_placement().x == 12 && node->get_placement().y == 10);

    node = load_css("#box{padding-inline:12px 14px;padding-left:9px;padding-block-start:7px;"
                    "margin-inline:auto;margin-block:5px 8px}");
    padding = node->css().get_padding();
    assert(value(padding.left) == 9 && value(padding.right) == 14 && value(padding.top) == 7);
    const auto margins = node->css().get_margins();
    assert(margins.left.is_predefined() && margins.right.is_predefined());
    assert(value(margins.top) == 5 && value(margins.bottom) == 8);

    node = load_css("#box{--pair:12px 14px;padding-inline:var(--pair);padding-left:9px;"
                    "padding-block:var(--missing, 7px 11px)}");
    padding = node->css().get_padding();
    assert(value(padding.left) == 9 && value(padding.right) == 14);
    assert(value(padding.top) == 7 && value(padding.bottom) == 11);
    node = load_css("#box{--gap:12px;padding-inline:var(--gap) var(--gap)}");
    padding = node->css().get_padding();
    assert(value(padding.left) == 12 && value(padding.right) == 12);
    node = load_css("#box{--a:var(--b);--b:var(--a);padding-inline:var(--a,5px)}");
    padding = node->css().get_padding();
    assert(value(padding.left) == 5 && value(padding.right) == 5);
    node = load_css("#box{--pair:12px 14px;padding-left:9px;padding-inline:var(--pair)!important;"
                    "padding-right:8px}");
    padding = node->css().get_padding();
    assert(value(padding.left) == 12 && value(padding.right) == 14);

    // A two-value shorthand validates as a unit. Neither a bad second value
    // nor a third token may partially replace the previous physical sides.
    node = load_css("#box{padding-left:3px;padding-right:4px;padding-inline:10px -1px;"
                    "padding-block:1px 2px 3px}");
    padding = node->css().get_padding();
    assert(value(padding.left) == 3 && value(padding.right) == 4 && value(padding.top) == 0);
    node = load_css("#box{--bad:10px -1px;padding-inline:var(--bad);padding-right:6px}");
    padding = node->css().get_padding();
    assert(value(padding.left) == 0 && value(padding.right) == 6);

    node = load_css("#parent{padding:5px 6px 7px 8px}#box{padding-inline:inherit;padding-block:inherit}");
    padding = node->css().get_padding();
    assert(value(padding.top) == 5 && value(padding.right) == 6);
    assert(value(padding.bottom) == 7 && value(padding.left) == 8);
    node = load_css("#parent{position:relative;height:100px}"
                    "#box{position:absolute;width:auto;height:auto;inset-inline:12px 14px;inset-block:7px 11px}");
    const auto box = node->get_placement();
    assert(box.x == 12 && box.y == 7 && box.width == 374 && box.height == 82);
    node = load_css("#box{padding-inline:clamp(5px,6vw,100px);font-size:clamp(12px,4vw,60px)}");
    assert(std::abs(value(node->css().get_padding().left) - app.content_width() * .06f) < .02f);
    app.handle_message(MSG_RESIZE, 700, 600);
    assert(app.document_->root()->select_one("#box") == node);
    assert(std::abs(value(node->css().get_padding().left) - app.content_width() * .06f) < .02f);
    assert(std::abs(node->css().get_font_size() - app.content_width() * .04f) < .02f);
}

static void test_gradient_compositing()
{
    BrowserApp app;
    litehtml::background_layer layer;
    layer.origin_box = layer.border_box = layer.clip_box = litehtml::position(10, 20, 2, 1);
    layer.repeat = litehtml::background_repeat_no_repeat;
    litehtml::background_layer::linear_gradient gradient;
    gradient.start = {10, 20}; gradient.end = {12, 20};
    gradient.color_space = litehtml::color_space_srgb;
    gradient.color_points = {{0, litehtml::web_color(255, 0, 0, 0)},
                             {1, litehtml::web_color(255, 0, 0, 255)}};
    app.container_.begin_draw(layer.clip_box);
    capture_image_pixels = true;
    image_background = {0, 255, 0, 255};
    app.container_.draw_linear_gradient(1, layer, gradient);
    assert(uploaded_image_pixels.size() == 2);
    const auto first = uploaded_image_pixels[0], second = uploaded_image_pixels[1];
    assert(first.Red >= 63 && first.Red <= 65 && first.Green >= 190 && first.Green <= 192);
    assert(second.Red >= 190 && second.Red <= 192 && second.Green >= 63 && second.Green <= 65);
    assert(first.Alpha == 255 && second.Alpha == 255);
    capture_image_pixels = false;
    app.container_.end_draw();
}

static void test_module_loader_and_history()
{
    BrowserApp app;
    app.window_ = 1;
    g_app = &app;
    routed_responses.clear(); request_urls.clear();
    const std::string origin = "https://esm.test";
    serial_messages.clear();
    response_body = "<!doctype html><html><head>"
        "<script nomodule>document.body.setAttribute('data-old','wrong')</script>"
        "<script type='module' src='/main.js'></script>"
        "<script type='module'>await new Promise(r=>document.addEventListener('DOMContentLoaded',r,{once:true}));"
        "document.body.setAttribute('data-tla','done')</script></head><body>"
        "<a id='route' href='/about'>Open route</a><p id='view'>Home</p><div style='height:1200px'></div>"
        "</body></html>";
    routed_responses[origin + "/main.js"] = fixture_response(origin + "/main.js", "text/javascript", R"JS(
        import {suffix} from './dep.js';
        export const shared = 'Shared';
        globalThis.entryRuns=(globalThis.entryRuns||0)+1;
        history.replaceState({page:'home'},'',location.href);
        document.getElementById('route').addEventListener('click',async event=>{
            event.preventDefault();
            const link=document.createElement('link');link.rel='stylesheet';link.href='/route.css';
            const loaded=new Promise((resolve,reject)=>{link.onload=resolve;link.onerror=reject});
            document.head.appendChild(link);await loaded;
            const page=await import('./route.js');
            history.pushState({page:'about'},'','/about');
            document.getElementById('view').textContent=page.title+suffix;
            scrollTo({top:100});
        });
        addEventListener('popstate',event=>{
            document.getElementById('view').textContent=event.state.page==='home'?'Home':'About';
        });
        addEventListener('resize',()=>document.body.setAttribute('data-width',innerWidth));
    )JS");
    routed_responses[origin + "/dep.js"] = fixture_response(origin + "/dep.js", "application/javascript",
        "globalThis.depRuns=(globalThis.depRuns||0)+1;export const suffix=' page';");
    routed_responses[origin + "/route.js"] = fixture_response(origin + "/route.js", "text/javascript",
        "import {shared} from './main.js';export const title=shared+' route';");
    routed_responses[origin + "/route.css"] = fixture_response(origin + "/route.css", "text/css", "#view{color:red}");
    app.navigate_to(origin + "/home");
    app.load_current_url();
    assert(app.script_runtime_->evaluate("if(typeof entryRuns!=='undefined')throw Error('module ran before deferred phase')"));
    settle_resources(app);
    const auto document = app.document_;
    auto *runtime = app.script_runtime_.get();
    const auto serial = app.document_serial_;
    assert(std::string(document->root()->select_one("body")->get_attr("data-tla", "")) == "done");
    assert(!document->root()->select_one("body")->get_attr("data-old"));
    assert(runtime->evaluate("if(entryRuns!==1||depRuns!==1)throw Error('module singleton')"));
    const auto target = document->root()->select_one("#route")->get_placement();
    app.process_pointer_click(app.content_x() + target.x + 5, app.content_y() + target.y + 5);
    assert(!app.load_pending_ && app.resources_pending());
    settle_resources(app);
    if (app.current_url_ != origin + "/about" || app.load_pending_)
    {
        std::fprintf(stderr, "Module route URL=%s error=%s body=%s\n", app.current_url_.c_str(),
                     runtime->last_error().c_str(), app.page_text_.c_str());
        for (const auto &message : serial_messages) std::fputs(message.c_str(), stderr);
    }
    assert(app.current_url_ == origin + "/about" && !app.load_pending_);
    assert(app.document_ == document && app.script_runtime_.get() == runtime && app.document_serial_ == serial);
    assert(app.page_text_.find("Shared route page") != std::string::npos);
    assert(std::count(request_urls.begin(), request_urls.end(), origin + "/main.js") == 1);
    assert(std::count(request_urls.begin(), request_urls.end(), origin + "/route.js") == 1);
    assert(std::count(request_urls.begin(), request_urls.end(), origin + "/route.css") == 1);
    assert(document->root()->select_one("#view")->css().get_color().red == 255);
    assert(app.scroll_y_ == 100);
    app.go_history(-1);
    settle_resources(app);
    assert(app.current_url_ == origin + "/home" && app.document_ == document && !app.load_pending_);
    assert(app.page_text_.find("Home") != std::string::npos);
    app.go_history(1);
    settle_resources(app);
    assert(app.current_url_ == origin + "/about" && app.script_runtime_.get() == runtime);
    app.handle_message(MSG_RESIZE, 614, 720);
    assert(std::string(document->root()->select_one("body")->get_attr("data-width", "")) == "600");
    g_app = nullptr;
}

static void test_module_fetch_policy()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear(); request_urls.clear();
    const std::string origin = "https://esm-policy.test";
    response_body = "<!doctype html><html><head>"
        "<script type='module' src='https://other.test/no.js' "
        "onerror=\"document.body.setAttribute('data-cross','blocked')\"></script>"
        "<script type='module' src='/integrity.js' integrity='unsupported' "
        "onerror=\"document.body.setAttribute('data-integrity','blocked')\"></script>"
        "<script type='module' src='/wrong-mime.js' "
        "onerror=\"document.body.setAttribute('data-mime','blocked')\"></script>"
        "<script type='module' src='/good.js'></script></head><body></body></html>";
    routed_responses[origin + "/wrong-mime.js"] = fixture_response(origin + "/wrong-mime.js", "text/plain",
        "document.body.setAttribute('data-unsafe','wrong')");
    routed_responses[origin + "/good.js"] = fixture_response(origin + "/good.js", "text/javascript",
        "document.body.setAttribute('data-good','done')");
    app.navigate_to(origin + "/"); app.load_current_url(); settle_resources(app);
    const auto body = app.document_->root()->select_one("body");
    assert(std::string(body->get_attr("data-cross", "")) == "blocked");
    assert(std::string(body->get_attr("data-integrity", "")) == "blocked");
    assert(std::string(body->get_attr("data-mime", "")) == "blocked");
    assert(std::string(body->get_attr("data-good", "")) == "done" && !body->get_attr("data-unsafe"));
    assert(std::find(request_urls.begin(), request_urls.end(), "https://other.test/no.js") == request_urls.end());
    assert(std::find(request_urls.begin(), request_urls.end(), origin + "/integrity.js") == request_urls.end());
}

static void test_grid_interaction_and_resize()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear();
    response_body = "<!doctype html><html><head><style>body{margin:0}"
        "#grid{display:grid;width:600px;grid-template-columns:repeat(2,minmax(0,1fr));gap:20px}"
        "#grid>a{display:block;height:30px}form{grid-column:1 / -1;margin:0;height:40px}"
        "@media(max-width:700px){#grid{width:400px;grid-template-columns:1fr}}"
        "</style></head><body><div id='grid'><a id='first' href='/first'>First</a>"
        "<a id='second' href='/second'>Second</a><form><input id='query' name='q'></form></div>"
        "<script>var gridLoads=1;var savedGrid=document.getElementById('grid');"
        "document.getElementById('second').addEventListener('click',function(){this.href='/clicked'})"
        "</script></body></html>";
    app.navigate_to("https://grid.test/wide");
    app.load_current_url();
    const auto root = app.document_->root();
    const auto first = root->select_one("#first"), second = root->select_one("#second");
    const auto input = root->select_one("#query");
    assert(first && second && input);
    const auto a = first->get_placement(), b = second->get_placement();
    assert(std::abs(a.width - 290) < .1f && std::abs(b.width - 290) < .1f);
    assert(std::abs(b.x - a.right() - 20) < .1f && std::abs(a.y - b.y) < .1f);
    const auto field = input->get_placement();
    app.process_pointer_click(app.content_x() + field.x + 5, app.content_y() + field.y + 5);
    assert(app.input_mode_ == BrowserInputMode::Page);
    type_scalars(app, {"中", "文"});
    app.handle_message(MSG_RESIZE, 614, 600);
    assert(app.document_->root()->select_one("#first") == first);
    assert(app.document_->root()->select_one("#query") == input);
    assert(std::string(input->get_attr("value")) == "中文");
    assert(app.script_runtime_->evaluate("if(gridLoads!==1||savedGrid!==document.getElementById('grid'))"
                                        "throw Error('grid resize replaced DOM or runtime')"));
    const auto narrow_a = first->get_placement(), narrow_b = second->get_placement();
    assert(std::abs(narrow_a.width - 400) < .1f && std::abs(narrow_b.width - 400) < .1f);
    assert(std::abs(narrow_a.x - narrow_b.x) < .1f && narrow_b.y >= narrow_a.bottom() + 19.9f);
    app.process_pointer_click(app.content_x() + narrow_b.x + 5, app.content_y() + narrow_b.y + 5);
    assert(app.load_pending_ && app.pending_url_ == "https://grid.test/clicked");

    // An inline grid is an atomic inline box, including its nested hit targets.
    response_body = "<!doctype html><html><head><style>body{margin:0}"
        "#inline{display:inline-grid;grid-template-columns:60px 80px;gap:10px;width:150px}"
        "a{display:block;height:30px}</style></head><body>Before "
        "<span id='inline'><a href='/unused'>One</a><a id='link' href='/inline'>Two</a></span> After</body></html>";
    app.navigate_to("https://grid.test/inline-fixture");
    app.load_current_url();
    const auto link = app.document_->root()->select_one("#link");
    const auto box = link->get_placement();
    assert(std::abs(box.width - 80) < .1f && box.height >= 30);
    app.process_pointer_click(app.content_x() + box.x + 5, app.content_y() + box.y + 5);
    assert(app.load_pending_ && app.pending_url_ == "https://grid.test/inline");

    // An overflowing descendant does not widen a stretched column-flex item.
    // Its own explicit minimum still applies and may legitimately overflow.
    for (const int minimum : {0, 400})
    {
        response_body = "<!doctype html><html><head><style>body{margin:0}"
            "#shell{display:flex;flex-direction:column;width:300px}main{min-width:" +
            std::to_string(minimum) + "px}#overflow{width:736px;height:10px}"
            "#grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:20px}"
            "#grid>*{height:20px}</style></head><body><div id='shell'><main id='main'>"
            "<div id='overflow'></div><div id='grid'><div id='a'></div><div id='b'></div></div>"
            "</main></div></body></html>";
        app.navigate_to("https://grid.test/column-" + std::to_string(minimum));
        app.load_current_url();
        const auto tree = app.document_->root();
        const float expected = std::max(300, minimum);
        assert(std::abs(tree->select_one("#main")->get_placement().width - expected) < .1f);
        assert(std::abs(tree->select_one("#a")->get_placement().width - (expected - 20) / 2) < .1f);
        assert(std::abs(tree->select_one("#overflow")->get_placement().width - 736) < .1f);
    }
}

// Reenter the real tokenizer through its documented container callback. All
// other behavior comes from BrowserContainer, including native font metrics.
class ReentrantTextContainer final : public litehtml::document_container
{
    BrowserContainer &delegate_;

public:
    std::function<void()> before_split;

    explicit ReentrantTextContainer(BrowserContainer &delegate) : delegate_(delegate) {}
    litehtml::uint_ptr create_font(const litehtml::font_description &description, const litehtml::document *document,
                                   litehtml::font_metrics *metrics) override
    { return delegate_.create_font(description, document, metrics); }
    void delete_font(litehtml::uint_ptr font) override { delegate_.delete_font(font); }
    litehtml::pixel_t text_width(const char *text, litehtml::uint_ptr font) override
    { return delegate_.text_width(text, font); }
    void draw_text(litehtml::uint_ptr hdc, const char *text, litehtml::uint_ptr font, litehtml::web_color color,
                   const litehtml::position &position) override
    { delegate_.draw_text(hdc, text, font, color, position); }
    litehtml::pixel_t pt_to_px(float points) const override { return delegate_.pt_to_px(points); }
    litehtml::pixel_t get_default_font_size() const override { return delegate_.get_default_font_size(); }
    const char *get_default_font_name() const override { return delegate_.get_default_font_name(); }
    void draw_list_marker(litehtml::uint_ptr hdc, const litehtml::list_marker &marker) override
    { delegate_.draw_list_marker(hdc, marker); }
    void load_image(const char *source, const char *base, bool redraw) override
    { delegate_.load_image(source, base, redraw); }
    void get_image_size(const char *source, const char *base, litehtml::size &size) override
    { delegate_.get_image_size(source, base, size); }
    void draw_image(litehtml::uint_ptr hdc, const litehtml::background_layer &layer, const std::string &url,
                    const std::string &base) override { delegate_.draw_image(hdc, layer, url, base); }
    void draw_solid_fill(litehtml::uint_ptr hdc, const litehtml::background_layer &layer,
                         const litehtml::web_color &color) override { delegate_.draw_solid_fill(hdc, layer, color); }
    void draw_linear_gradient(litehtml::uint_ptr hdc, const litehtml::background_layer &layer,
                              const litehtml::background_layer::linear_gradient &gradient) override
    { delegate_.draw_linear_gradient(hdc, layer, gradient); }
    void draw_radial_gradient(litehtml::uint_ptr hdc, const litehtml::background_layer &layer,
                              const litehtml::background_layer::radial_gradient &gradient) override
    { delegate_.draw_radial_gradient(hdc, layer, gradient); }
    void draw_conic_gradient(litehtml::uint_ptr hdc, const litehtml::background_layer &layer,
                             const litehtml::background_layer::conic_gradient &gradient) override
    { delegate_.draw_conic_gradient(hdc, layer, gradient); }
    void draw_borders(litehtml::uint_ptr hdc, const litehtml::borders &borders, const litehtml::position &position,
                      bool root) override { delegate_.draw_borders(hdc, borders, position, root); }
    void set_caption(const char *caption) override { delegate_.set_caption(caption); }
    void set_base_url(const char *base) override { delegate_.set_base_url(base); }
    void link(const litehtml::document::ptr &document, const litehtml::element::ptr &element) override
    { delegate_.link(document, element); }
    void on_anchor_click(const char *url, const litehtml::element::ptr &element) override
    { delegate_.on_anchor_click(url, element); }
    void on_mouse_event(const litehtml::element::ptr &element, litehtml::mouse_event event) override
    { delegate_.on_mouse_event(element, event); }
    void set_cursor(const char *cursor) override { delegate_.set_cursor(cursor); }
    void transform_text(litehtml::string &text, litehtml::text_transform transform) override
    { delegate_.transform_text(text, transform); }
    void import_css(litehtml::string &text, const litehtml::string &url, litehtml::string &base) override
    { delegate_.import_css(text, url, base); }
    void set_clip(const litehtml::position &position, const litehtml::border_radiuses &radii) override
    { delegate_.set_clip(position, radii); }
    void del_clip() override { delegate_.del_clip(); }
    void get_viewport(litehtml::position &position) const override { delegate_.get_viewport(position); }
    litehtml::element::ptr create_element(const char *name, const litehtml::string_map &attributes,
                                          const litehtml::document::ptr &document) override
    { return delegate_.create_element(name, attributes, document); }
    void get_media_features(litehtml::media_features &features) const override
    { delegate_.get_media_features(features); }
    void get_language(litehtml::string &language, litehtml::string &culture) const override
    { delegate_.get_language(language, culture); }
    void split_text(const char *text, const std::function<void(const char *)> &on_word,
                     const std::function<void(const char *)> &on_space) override
    {
        auto callback = std::move(before_split);
        before_split = {};
        if (callback) callback();
        delegate_.split_text(text, on_word, on_space);
    }
};

static void test_text_render_budget_isolation()
{
    BrowserApp app;
    ReentrantTextContainer container(app.container_);
    auto make_document = [&]
    {
        BrowserParserScope scope;
        auto document = litehtml::document::createFromString(
            "<!doctype html><html><body><div id='budget'></div><div id='probe'></div></body></html>", &container);
        assert(document && document->root());
        return document;
    };
    const auto document = make_document(), nested = make_document();
    const auto budget = document->root()->select_one("#budget"), probe = document->root()->select_one("#probe");
    const auto nested_budget = nested->root()->select_one("#budget");
    const auto text = std::make_shared<litehtml::el_text>("alpha beta", document);
    probe->appendChild(text);
    auto renderers = [](const litehtml::element::ptr &element)
    {
        unsigned count = 0;
        element->run_on_renderers([&](const std::shared_ptr<litehtml::render_item> &) { ++count; return true; });
        return count;
    };
    auto check_probe = [&]
    {
        assert(probe->children().size() == 1 && probe->children().front() == text);
        assert(text->data() == "alpha beta" && renderers(text) == 3);
    };
    document->rebuild();
    check_probe();

    // The nested build exhausts its own 50k-part allowance during the outer
    // tokenizer call. A process/thread-global allowance would also exhaust A.
    std::string many_words;
    many_words.reserve(120000);
    for (unsigned index = 0; index < 60000; ++index) many_words += "x ";
    const auto nested_text = std::make_shared<litehtml::el_text>(many_words.c_str(), nested);
    nested_budget->appendChild(nested_text);
    unsigned nested_builds = 0;
    container.before_split = [&] { ++nested_builds; nested->rebuild(); };
    document->rebuild();
    assert(nested_builds == 1 && renderers(nested_text) == 1 && nested_text->data() == many_words);
    check_probe();

    // Rebuilding the same DOM starts a fresh allowance after both kinds of
    // exhaustion. Removing the large Text preserves the existing small Text.
    for (const auto &large : {many_words, std::string(4 * 1024 * 1024 - 1, 'q') + " "})
    {
        const auto large_text = std::make_shared<litehtml::el_text>(large.c_str(), document);
        budget->appendChild(large_text);
        document->rebuild();
        assert(renderers(text) == 1 && text->data() == "alpha beta");
        assert(large_text->data() == large && budget->children().size() == 1);
        budget->removeChild(large_text);
        document->rebuild();
        check_probe();
        document->rebuild();
        check_probe();
    }

    // A throwing embedder callback must unwind the render scope as well.
    container.before_split = [] { throw std::runtime_error("injected tokenizer failure"); };
    bool caught = false;
    try { document->rebuild(); }
    catch (const std::runtime_error &) { caught = true; }
    assert(caught);
    const std::string full_budget(4 * 1024 * 1024 - 1, 'q');
    const auto after_failure = std::make_shared<litehtml::el_text>((full_budget + " ").c_str(), document);
    budget->appendChild(after_failure);
    document->rebuild();
    assert(renderers(after_failure) == 2 && renderers(text) == 1);
    budget->removeChild(after_failure);
    document->rebuild();
    check_probe();
}

static void test_dom_text_rendering()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear();
    response_body = "<!doctype html><html><head><meta charset='utf-8'><style>body{margin:0}"
        "#grid{display:grid;width:220px;grid-template-columns:100px 100px;gap:20px}"
        "#grid>div{height:10px}#flex{display:flex;width:220px;justify-content:space-between}"
        "#flex>div{width:50px;height:10px}#copy-grid{display:grid;width:220px;grid-template-columns:1fr 1fr;gap:20px}"
        "#message{display:block;font-size:16px;line-height:20px}#literal{white-space:pre}"
        "</style></head><body><div id='grid'><div id='grid-a'></div><div id='grid-b'></div></div>"
        "<div id='flex'><div id='flex-a'></div><div id='flex-b'></div></div>"
        "<div id='copy-grid'><div><a id='message' href='/text-hit'></a></div><div id='copy-b'>Other</div></div>"
        "<div id='literal'></div><div id='bounded'></div><script>"
        "var gridStart=document.createTextNode(''),gridEnd=document.createTextNode('');"
        "var flexStart=document.createTextNode(''),flexEnd=document.createTextNode('');"
        "var g=document.getElementById('grid'),f=document.getElementById('flex');"
        "g.insertBefore(gridStart,g.firstChild);g.appendChild(gridEnd);"
        "f.insertBefore(flexStart,f.firstChild);f.appendChild(flexEnd);"
        "var originalMessage='这是由脚本创建的一个完整文本节点，它需要按照正常的中文换行规则排版，同时保持节点引用和DOM内容不变。 More words.';"
        "var heldMessage=document.createTextNode(originalMessage);document.getElementById('message').appendChild(heldMessage);"
        "var literalData='one\\t  two\\nthree';var heldLiteral=document.createTextNode(literalData);"
        "document.getElementById('literal').appendChild(heldLiteral);"
        "document.getElementById('message').addEventListener('click',function(event){window.realTextHit=event.target===this});"
        "</script></body></html>";
    app.navigate_to("https://text.test/anchors");
    app.load_current_url();
    auto node = [&](const char *selector) { auto result = app.document_->root()->select_one(selector); assert(result); return result; };
    auto count_renderers = [](const litehtml::element::ptr &element) {
        unsigned count = 0;
        element->run_on_renderers([&](const std::shared_ptr<litehtml::render_item> &) { ++count; return true; });
        return count;
    };
    auto check_empty = [&] {
        const auto grid = node("#grid"), flex = node("#flex");
        assert(grid->children().size() == 4 && flex->children().size() == 4);
        assert(!grid->children().front()->get_render_item() && !grid->children().back()->get_render_item());
        assert(!flex->children().front()->get_render_item() && !flex->children().back()->get_render_item());
        const auto a = node("#grid-a")->get_placement(), b = node("#grid-b")->get_placement();
        assert(std::abs(a.x - grid->get_placement().x) < .1f && std::abs(a.y - b.y) < .1f);
        assert(std::abs(b.x - a.x - 120) < .1f && std::abs(grid->get_placement().height - 10) < .1f);
        assert(std::abs(node("#flex-a")->get_placement().x - flex->get_placement().x) < .1f);
        assert(std::abs(node("#flex-b")->get_placement().x - flex->get_placement().x - 170) < .1f);
        assert(std::abs(flex->get_placement().height - 10) < .1f);
    };
    check_empty();
    auto original_text = node("#message")->children().front();
    const auto original_nodes = app.script_runtime_->live_nodes();
    assert(node("#message")->children().size() == 1 && count_renderers(original_text) > 10);
    const auto message = node("#message")->get_placement(), text = original_text->get_placement();
    assert(message.width <= 100.1f && text.width <= 100.1f && text.height >= 40);
    assert(text.x >= message.x - .1f && text.right() <= message.right() + .1f);
    assert(text.y >= message.y - .1f && text.bottom() <= message.bottom() + .1f);
    assert(std::abs(node("#copy-b")->get_placement().x - message.x - 120) < .1f);
    assert(count_renderers(node("#literal")->children().front()) == 1);
    assert(app.script_runtime_->evaluate(
        "if(document.getElementById('message').childNodes.length!==1||heldMessage!==document.getElementById('message').firstChild||"
        "heldMessage.data!==originalMessage||heldLiteral.data!==literalData||document.querySelectorAll('#message *').length!==0)"
        "throw Error('render-only text escaped into DOM');"
        "if(g.firstChild!==gridStart||g.lastChild!==gridEnd||f.firstChild!==flexStart||f.lastChild!==flexEnd)"
        "throw Error('empty anchor identity changed')"));
    // The original DOM Text owns geometry across all rendered lines; native hit
    // testing must expose its real DOM parent rather than a layout-only word.
    const auto hit = app.document_->root_render()->get_element_by_point(text.x + 2, text.y + 2, text.x + 2, text.y + 2, {});
    assert(hit == node("#message"));
    app.script_runtime_->dispatch(hit, "click");
    assert(app.script_runtime_->evaluate("if(!realTextHit)throw Error('native text hit exposed a layout proxy')"));
    app.script_runtime_->collect_garbage();
    assert(app.script_runtime_->live_nodes() == original_nodes);
    assert(app.script_runtime_->evaluate("gridStart.data='Label';flexStart.data='x';"));
    app.sync_script_document();
    assert(count_renderers(node("#grid")->children().front()) == 1);
    assert(node("#grid-a")->get_placement().x > node("#grid")->get_placement().x + 100);
    assert(node("#flex-a")->get_placement().x > node("#flex")->get_placement().x + 1);
    assert(app.script_runtime_->evaluate("gridStart.data='';flexStart.data='';"));
    app.sync_script_document();
    check_empty();
    assert(node("#message")->children().front() == original_text);
    assert(app.script_runtime_->evaluate("if(g.firstChild!==gridStart||f.firstChild!==flexStart||heldMessage.data!==originalMessage)throw Error('Text mutation replaced DOM')"));
    // Fragmentation has a bounded per-tree budget. Exhaustion preserves all
    // DOM text using the previous single-leaf layout, rather than truncating it.
    assert(app.script_runtime_->evaluate("var hugeText=document.createTextNode('x '.repeat(60000));document.getElementById('bounded').appendChild(hugeText)"));
    app.sync_script_document();
    assert(count_renderers(node("#bounded")->children().front()) == 1);
    assert(app.script_runtime_->evaluate("if(hugeText.data.length!==120000||document.getElementById('bounded').childNodes.length!==1)throw Error('text budget truncated DOM')"));
    test_text_render_budget_isolation();
}

int main()
{
    BrowserApp app;
    app.window_ = 1;
    test_scripts(app);
    test_navigation_find_cache(app);
    test_load_rollback(app);
    test_stop_after_page_load(app);
    test_progressive_resources(app);
    test_cache_bounds();
    test_clip(app);
    test_image_alpha(app);
    test_event_queue(app);
    test_modern_chrome();
    test_web_forms();
    test_form_rebuild_focus_and_clipboard();
    test_deferred_input_click_and_submit();
    test_deferred_input_focus_and_resize_order();
    test_deferred_input_paste_ownership();
    test_deferred_input_stop_and_nested_fetch();
    test_deferred_input_url_interrupt();
    test_deferred_input_capacity();
    test_script_native_submission();
    test_dynamic_script_queue();
    test_async_script_lifecycle();
    test_removed_script_load_handlers();
    test_native_mouse_gesture();
    test_download_controls();
    test_flex_out_of_flow();
    test_inline_vector_with_full_transfer_queue();
    test_indefinite_percentage_image_height();
    test_logical_spacing();
    test_gradient_compositing();
    test_grid_interaction_and_resize();
    test_module_loader_and_history();
    test_module_fetch_policy();
    test_dom_text_rendering();
    assert(browser_parser_live_allocations() == 0);
}
