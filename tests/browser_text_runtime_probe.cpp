// Render local HTML through the production browser and the real text syscall.
#include "browser_fetch.h"
#include "browser_http_bridge.h"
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
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#define BROWSER_APP_TESTING
#define private public
#include "../user/browser/browser_app.cpp"
#undef private

extern "C" unsigned long long xapi_UserLogin(char *username, char *password);
extern "C" long long __real_xapi_DrawTextEx(HDLE, int, int, const char *, const XTextStyle *, unsigned,
                                             const XTextRect *);
extern "C" XImeResult __real_xapi_ImeSetContext(const XImeContext *);
static XImeContext native_ime {};
extern "C" XImeResult __wrap_xapi_ImeSetContext(const XImeContext *context)
{
    if (context) native_ime = *context;
    return __real_xapi_ImeSetContext(context);
}


namespace
{
struct TextCall
{
    int x, y;
    XTextStyle style;
    XTextRect clip;
    bool clipped;
    std::string text;
};
std::vector<TextCall> calls;
unsigned failures;
bool collect;

void check(const char *name, bool success)
{
    char message[256];
    std::snprintf(message, sizeof(message), "BROWSER_TEXT %s %s\n", success ? "PASS" : "FAIL", name);
    xapi_OutputSerial(message);
    if (!success) ++failures;
}

void snapshot(BrowserApp &app, const char *name)
{
    xapi_RefreshWindow(app.window_);
    char message[160];
    std::snprintf(message, sizeof(message), "BROWSER_TEXT SNAPSHOT %s\n", name);
    xapi_OutputSerial(message);
    for (unsigned i = 0; i < 30; ++i) xapi_Sleep(100);
}

std::string fixture()
{
    std::string html = "<!doctype html><html><head><meta charset=\"utf-8\"><style>"
        "html,body{margin:0;padding:0;background:white;color:black}"
        "body{padding:14px 24px}p{margin:0;height:62px;line-height:54px;border-bottom:1px solid #dce3eb}"
        ".mono{font-family:monospace}.clip{overflow:hidden;width:240px;height:24px;margin:16px 0;"
        "white-space:nowrap;border:1px solid #ee5555;font-size:36px;line-height:48px}"
        "</style></head><body><input id='font-field' value='AV中' "
        "style='font-size:24px;width:280px;height:36px;display:block;margin-bottom:12px'>";
    for (unsigned face = 0; face < 2; ++face)
        for (const unsigned size : {8U, 16U, 24U, 36U})
        {
            char row[512];
            std::snprintf(row, sizeof(row),
                "<p class=\"%s\" style=\"font-size:%upx\"><span>%s%02u_HAgyp</span> "
                "<span>中英对齐</span> <span>Éé Àà gjpqy AV</span></p>",
                face ? "mono" : "ui", size, face ? "MONO" : "CSS", size);
            html += row;
        }
    return html + "<div class=\"clip\">Agyp 中英 Éé AV clipped at both edges</div>"
        "<div style=\"height:900px\"></div><p style=\"font-size:24px\">Scroll tail 中英 gjpqy</p></body></html>";
}

std::map<std::string, int> labels(const char *stage, BrowserApp &app)
{
    std::map<std::string, int> baselines;
    std::set<unsigned> sizes;
    bool baseline_api = true, client_clip = true;
    for (const auto &call : calls)
    {
        if (call.style.unit != XTEXT_SIZE_EM_PIXELS) continue;
        if (call.text.find("CSS") != 0 && call.text.find("MONO") != 0) continue;
        baseline_api &= call.style.anchor == XTEXT_ANCHOR_BASELINE;
        client_clip &= call.clipped && call.clip.y >= app.content_y() && call.clip.x >= app.content_x();
        sizes.insert(call.style.size);
        baselines[call.text] = call.y;
        XTextMetrics metrics {};
        const bool measured = xapi_GetTextMetrics(&call.style, call.text.c_str(), &metrics) == 0;
        check("font-metrics-available", measured && metrics.ascent > 0 && metrics.descent >= 0);
        const int left = std::max(call.clip.x, call.x + metrics.ink_left);
        const int top = std::max(call.clip.y, call.y + metrics.ink_top);
        const int right = std::min(call.clip.x + call.clip.width, call.x + metrics.ink_right);
        const int bottom = std::min(call.clip.y + call.clip.height, call.y + metrics.ink_bottom);
        unsigned ink = 0;
        if (right > left && bottom > top)
        {
            std::vector<XCOLORA> pixels(static_cast<std::size_t>(right - left) * (bottom - top));
            xapi_ReadBufferA(app.window_, left, top, right - left, bottom - top, pixels.data());
            for (const auto &pixel : pixels)
                if (pixel.Red < 200 && pixel.Green < 200 && pixel.Blue < 200) ++ink;
        }
        check("run-ink-at-measured-baseline", ink > 0);
        char message[512];
        std::snprintf(message, sizeof(message),
            "BROWSER_TEXT COORD stage=%s text=%s font=%u size=%u x=%d baseline=%d ascent=%d descent=%d "
            "ink=%d,%d,%d,%d clip=%d,%d,%d,%d\n", stage, call.text.c_str(), call.style.font, call.style.size,
            call.x, call.y, metrics.ascent, metrics.descent, metrics.ink_left, metrics.ink_top,
            metrics.ink_right, metrics.ink_bottom, call.clip.x, call.clip.y, call.clip.width, call.clip.height);
        xapi_OutputSerial(message);
    }
    check("CSS-baseline-api", baseline_api && !baselines.empty());
    check("CSS-client-clip", client_clip && !baselines.empty());
    if (std::strcmp(stage, "initial") == 0) check("CSS-8-16-24-36-sizes", sizes == std::set<unsigned>{8,16,24,36});
    return baselines;
}

unsigned colored_column(BrowserApp &app, int x, int y, int height, unsigned rgba)
{
    if (height <= 0) return 0;
    std::vector<XCOLORA> pixels(height);
    xapi_ReadBufferA(app.window_, x, y, 1, height, pixels.data());
    unsigned ink = 0;
    for (const auto &pixel : pixels)
        if (pixel.Red == (rgba >> 24) && pixel.Green == ((rgba >> 16) & 255) &&
            pixel.Blue == ((rgba >> 8) & 255)) ++ink;
    return ink;
}

void caret_probe(BrowserApp &app)
{
    const std::string value = "AV中";
    app.focus_url(false);
    std::memcpy(app.url_input_, value.c_str(), value.size() + 1);
    app.input_len_ = value.size();
    app.input_cursor_ = 1;
    app.input_anchor_ = 0;
    app.update_ime_context();
    const auto style = browser_ui::text_style(10);
    int exact = 0;
    XTextMetrics full {}, prefix {};
    check("chrome-caret-query", xapi_GetTextPosition(&style, value.c_str(), 1, &exact) == 0 &&
          xapi_GetTextMetrics(&style, value.c_str(), &full) == 0 &&
          xapi_GetTextMetrics(&style, "A", &prefix) == 0);
    const auto view = browser_ui::input_view(value.c_str(), value.size(), 1, 400);
    check("chrome-full-run-caret", view.caret == std::max(0, exact - full.ink_left));
    const auto field = app.chrome_layout().address_text;
    const int chrome_x = field.x + 3 + view.caret;
    check("chrome-IME-origin", native_ime.caret_x == chrome_x);
    app.render_header();
    check("chrome-caret-pixels", colored_column(app, chrome_x, field.y + 7, 17,
                                                 app.chrome_theme().accent) > 0);
    char message[256];
    std::snprintf(message, sizeof(message),
        "BROWSER_TEXT CARET kind=chrome raw=%d prefix=%d ink-left=%d visible=%d x=%d ime-x=%d\n",
        exact, prefix.advance_x, full.ink_left, view.caret, chrome_x, native_ime.caret_x);
    xapi_OutputSerial(message);

    auto input = app.document_->root()->select_one("#font-field");
    const auto index = app.forms_.index_of(input);
    check("CSS-field-model", input && index < app.forms_.controls.size());
    if (!input || index >= app.forms_.controls.size()) return;
    app.focus_form(index, false);
    app.page_cursor_ = 1;
    app.page_anchor_ = 0;
    app.update_ime_context();
    calls.clear();
    app.render_header();
    app.render_content();
    const auto css_style = app.container_.font_style(input->css().get_font());
    const auto box = input->get_placement();
    const auto css_view = browser_ui::input_view(value.c_str(), value.size(), 1,
        std::max(0, static_cast<int>(box.width) - 8), css_style);
    const int native_x = static_cast<int>(box.x) + 4 + css_view.caret;
    const int native_y = static_cast<int>(box.y) + app.content_y() - app.scroll_y_;
    check("CSS-field-EM-style", css_style.unit == XTEXT_SIZE_EM_PIXELS && css_style.size == 24);
    check("CSS-field-IME-origin", native_ime.caret_x == native_x);
    check("CSS-field-caret-pixels", colored_column(app, native_x, native_y + 3,
          std::max(0, static_cast<int>(box.height) - 6), 0x255fdbff) > 0);
    check("CSS-field-text-drawn", std::any_of(calls.begin(), calls.end(), [&](const TextCall &call) {
        return call.text == value && call.style.unit == XTEXT_SIZE_EM_PIXELS && call.style.size == 24 &&
               call.style.anchor == XTEXT_ANCHOR_REFERENCE;
    }));
    std::snprintf(message, sizeof(message),
        "BROWSER_TEXT CARET kind=CSS-field size=24 visible=%d x=%d ime-x=%d y=%d\n",
        css_view.caret, native_x, native_ime.caret_x, native_y);
    xapi_OutputSerial(message);
    snapshot(app, "browser-text-caret");
}

void clipped_pixels(BrowserApp &app)
{
    const int top = app.content_y();
    xapi_DrawRect(app.window_, 0, top, 319, top + 139, 0xffffffff, true);
    app.container_.begin_draw(litehtml::position(30, top + 20, 240, 84));
    litehtml::font_description description;
    description.size = 36;
    const auto font = app.container_.create_font(description, nullptr, nullptr);
    calls.clear();
    app.container_.draw_text(app.window_, "Agyp中英 Éé AV clipped", font, {0,0,0,255},
                             litehtml::position(-8, top + 10, 600, 60));
    app.container_.delete_font(font);
    app.container_.end_draw();
    check("clipped-whole-UTF8-run", calls.size() == 1 && calls[0].x == -8);
    std::vector<XCOLORA> pixels(320 * 140);
    xapi_ReadBufferA(app.window_, 0, top, 320, 140, pixels.data());
    unsigned ink = 0, outside = 0;
    int min_x = 320, min_y = 140, max_x = -1, max_y = -1;
    for (int y = 0; y < 140; ++y)
        for (int x = 0; x < 320; ++x)
        {
            const auto &pixel = pixels[y * 320 + x];
            if (pixel.Red == 255 && pixel.Green == 255 && pixel.Blue == 255) continue;
            ++ink;
            min_x = std::min(min_x, x); min_y = std::min(min_y, y);
            max_x = std::max(max_x, x); max_y = std::max(max_y, y);
            if (x < 30 || x >= 270 || y < 20 || y >= 104) ++outside;
        }
    check("clipped-ink-present", ink > 20);
    check("clipped-no-pixels-outside", outside == 0);
    char message[256];
    std::snprintf(message, sizeof(message), "BROWSER_TEXT PIXELS ink=%u outside=%u bbox=%d,%d,%d,%d\n",
                  ink, outside, min_x, min_y + top, max_x + 1, max_y + top + 1);
    xapi_OutputSerial(message);
    snapshot(app, "browser-text-clip");
}
} // namespace

extern "C" long long __wrap_xapi_DrawTextEx(HDLE handle, int x, int y, const char *text, const XTextStyle *style,
                                             unsigned color, const XTextRect *clip)
{
    if (collect && text && style) calls.push_back({x, y, *style, clip ? *clip : XTextRect{}, clip != nullptr, text});
    return __real_xapi_DrawTextEx(handle, x, y, text, style, color, clip);
}

extern "C" int browser_text_probe(int, char **, char **) asm("_Z4mainiPPcS0_");
extern "C" int browser_text_probe(int, char **, char **)
{
    try
    {
        check("authenticate", static_cast<long long>(xapi_UserLogin((char *)"browserprobe",
                                                                  (char *)"FormsProbe123")) == 0);
        BrowserApp app;
        app.initialize_window();
        check("native-window", app.window_ != 0);
        // Let the initial desktop/window composition finish before the first
        // screenshot; the pixel assertions below still read the real sheet.
        xapi_Sleep(2000);
        app.current_url_ = "about:text-calibration";
        app.load_pending_ = false;
        app.container_.set_viewport(app.content_width(), app.content_height());
        const auto html = fixture();
        app.document_ = litehtml::document::createFromString(html.c_str(), &app.container_,
                                                            browser_master_css(), BROWSER_USER_CSS);
        check("native-HTML-document", static_cast<bool>(app.document_));
        if (app.document_)
        {
            app.document_->render(app.content_width());
            app.forms_.collect(app.document_->root());
            collect = true;
            calls.clear();
            app.render_content();
            const auto initial = labels("initial", app);
            snapshot(app, "browser-text-initial");
            app.scroll_y_ = 96;
            calls.clear();
            app.render_content();
            const auto scrolled = labels("scrolled", app);
            unsigned compared = 0;
            bool correct = true;
            for (const auto &row : scrolled)
                if (initial.count(row.first)) { ++compared; correct &= row.second == initial.at(row.first) - 96; }
            check("scroll-baseline-delta", compared > 0 && correct);
            snapshot(app, "browser-text-scrolled");
            caret_probe(app);
            clipped_pixels(app);
        }
        collect = false;
        g_app = nullptr;
        xapi_CloseWindow(app.window_);
    }
    catch (const std::exception &error) { ++failures; xapi_OutputSerial(const_cast<char *>(error.what())); }
    catch (...) { ++failures; }
    char message[128];
    std::snprintf(message, sizeof(message), "BROWSER_TEXT COMPLETE failures=%u\n", failures);
    xapi_OutputSerial(message);
    return failures ? 1 : 0;
}
