// Production browser renderer/decoder/XAPI, driven without any network resource.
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
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#define BROWSER_APP_TESTING
#define private public
#include "../user/browser/browser_app.cpp"
#undef private

namespace
{

unsigned int failures;
constexpr XCOLORA PAGE {20, 80, 140, 255};

void check(const char *name, bool ok)
{
    char message[240];
    std::snprintf(message, sizeof(message), "BROWSER_ALPHA %s %s\n", ok ? "PASS" : "FAIL", name);
    xapi_OutputSerial(message);
    if (!ok) ++failures;
}

bool same(const XCOLORA &actual, const XCOLORA &expected, int tolerance = 0)
{
    return std::abs(int(actual.Red) - expected.Red) <= tolerance &&
           std::abs(int(actual.Green) - expected.Green) <= tolerance &&
           std::abs(int(actual.Blue) - expected.Blue) <= tolerance && actual.Alpha == expected.Alpha;
}

XCOLORA read_pixel(BrowserApp &app, int x, int y)
{
    XCOLORA pixel {};
    xapi_ReadBufferA(app.window_, x, y, 1, 1, &pixel);
    return pixel;
}

std::string encoded_html(const std::string &html)
{
    static const char hex[] = "0123456789ABCDEF";
    std::string result = "data:text/html;charset=utf-8,";
    for (unsigned char ch : html)
    {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) result += ch;
        else { result += '%'; result += hex[ch >> 4]; result += hex[ch & 15]; }
    }
    return result;
}

void settle(BrowserApp &app)
{
    const auto start = browser_http_now_ms();
    while ((app.load_pending_ || app.resources_pending()) && browser_http_now_ms() - start < 5000)
    {
        app.drain_messages();
        if (app.load_pending_) app.load_current_url();
        app.pump_resources();
        if (app.need_redraw_) app.render();
        xapi_Sleep(1);
    }
    if (app.need_redraw_) app.render();
    check("data-page-settled", !app.load_pending_ && !app.loading_ && !app.resources_pending());
}

BrowserDecodedImage source_image()
{
    BrowserDecodedImage image;
    image.width = 3;
    image.height = 1;
    image.pixels = {{201, 17, 89, 0}, {255, 0, 0, 128}, {12, 34, 56, 255}};
    return image;
}

void test_page_image(BrowserApp &app)
{
    // The PNG contains nonzero RGB under alpha zero, a half-red pixel, and an
    // opaque pixel. It is decoded by the product codec and painted by litehtml.
    const std::string html =
        "<!doctype html><html><head><title>Image alpha regression</title><style>"
        "body{margin:0;background:#14508c;color:white;font-size:18px}"
        "h1{margin:24px 32px;font-size:26px}"
        "#image{position:absolute;left:32px;top:90px;width:192px;height:64px}"
        "#rgba{position:absolute;left:32px;top:210px;width:192px;height:48px;background:rgba(255,0,0,.5)}"
        "</style></head><body><h1>RGBA source-over regression</h1>"
        "<img id='image' src='data:image/png;base64,"
        "iVBORw0KGgoAAAANSUhEUgAAAAMAAAABCAYAAAAb4BS0AAAAFUlEQVR4nGM4KRjJ8J+BoYFHyeI/ABorBBi+hN6jAAAAAElFTkSuQmCC'>"
        "<p style='position:absolute;left:32px;top:160px'>Transparent / 50% red / opaque</p>"
        "<div id='rgba'></div></body></html>";
    const auto url = encoded_html(html);
    check("fixture-url-within-address-limit", url.size() < 4096);
    app.navigate_to(url);
    settle(app);
    check("html-document-created", bool(app.document_));
    if (!app.document_) return;
    const auto element = app.document_->root()->select_one("#image");
    check("data-png-element-present", bool(element));
    if (!element) return;
    const auto box = element->get_placement();
    check("data-png-scaled-layout", int(box.width) == 192 && int(box.height) == 64);
    const int x = static_cast<int>(box.x), y = app.content_y() + static_cast<int>(box.y) - app.scroll_y_;
    check("transparent-png-preserves-page", same(read_pixel(app, x + 20, y + 20), PAGE));
    check("half-png-mixes-with-page", same(read_pixel(app, x + 90, y + 20), {138, 40, 70, 255}, 1));
    check("opaque-png-replaces-pixel", same(read_pixel(app, x + 160, y + 20), {12, 34, 56, 255}));
    check("image-outside-pixel-unchanged", same(read_pixel(app, x - 2, y + 20), PAGE));

    const auto rgba = app.document_->root()->select_one("#rgba");
    check("rgba-background-present", bool(rgba));
    if (rgba)
    {
        const auto rectangle = rgba->get_placement();
        check("css-rgba-background-source-over", same(read_pixel(app, rectangle.x + 20,
            app.content_y() + rectangle.y + 20 - app.scroll_y_), {138, 40, 70, 255}, 1));
    }
}

void test_scaled_clip(BrowserApp &app)
{
    const int x = 300, y = app.content_y() + 90;
    xapi_DrawRect(app.window_, x - 8, y - 8, x + 104, y + 40, 0x14508cff, true);
    const auto image = source_image();
    const litehtml::position clip(x + 12, y + 8, 72, 16);
    app.container_.blit_image(app.window_, image, litehtml::position(x, y, 96, 32), clip);
    bool outside_unchanged = true;
    std::vector<XCOLORA> pixels(112 * 48);
    xapi_ReadBufferA(app.window_, x - 8, y - 8, 112, 48, pixels.data());
    for (int py = 0; py < 48; ++py)
        for (int px = 0; px < 112; ++px)
        {
            const int actual_x = x - 8 + px, actual_y = y - 8 + py;
            const bool inside = actual_x >= x + 12 && actual_x < x + 84 && actual_y >= y + 8 && actual_y < y + 24;
            if (!inside && !same(pixels[py * 112 + px], PAGE)) outside_unchanged = false;
        }
    check("scaled-image-does-not-write-outside-clip", outside_unchanged);
    check("clipped-transparent-keeps-background", same(read_pixel(app, x + 20, y + 12), PAGE));
    check("clipped-scaled-half-alpha", same(read_pixel(app, x + 44, y + 12), {138, 40, 70, 255}, 1));
    check("clipped-scaled-opaque-alpha", same(read_pixel(app, x + 76, y + 12), {12, 34, 56, 255}));
}

void test_destination_alpha(BrowserApp &app)
{
    const auto image = source_image();
    const int x = 300, y = app.content_y() + 210;
    std::vector<XCOLORA> background(96 * 32, XCOLORA {20, 80, 140, 128});
    xapi_WriteBufferA(app.window_, x, y, 96, 32, background.data());
    const litehtml::position box(x, y, 96, 32);
    app.container_.blit_image(app.window_, image, box, box);
    check("transparent-source-preserves-translucent-destination", same(read_pixel(app, x + 16, y + 12), {20, 80, 140, 128}));
    check("half-source-over-half-destination", same(read_pixel(app, x + 44, y + 12), {177, 27, 47, 192}, 1));
    check("opaque-source-over-translucent-destination", same(read_pixel(app, x + 76, y + 12), {12, 34, 56, 255}));
    std::fill(background.begin(), background.end(), XCOLORA {20, 80, 140, 0});
    xapi_WriteBufferA(app.window_, x, y, 96, 32, background.data());
    app.container_.blit_image(app.window_, image, box, box);
    check("half-source-over-transparent-destination", same(read_pixel(app, x + 44, y + 12), {255, 0, 0, 128}));
    // Return the test area to an opaque page so the screenshot illustrates the
    // page/image composition rather than the intentionally translucent fixture.
    xapi_DrawRect(app.window_, x, y, x + 96, y + 32, 0x14508cff, true);
}

void snapshot(BrowserApp &app)
{
    xapi_RefreshWindow(app.window_);
    xapi_OutputSerial(const_cast<char *>("BROWSER_ALPHA SNAPSHOT alpha-page\n"));
    for (unsigned int i = 0; i < 25; ++i) xapi_Sleep(100);
}

} // namespace

extern "C" int browser_alpha_probe(int, char **, char **) asm("_Z4mainiPPcS0_");
extern "C" int browser_alpha_probe(int, char **, char **)
{
    try
    {
        BrowserApp app;
        app.initialize_window();
        check("native-window-created", app.window_ != 0);
        test_page_image(app);
        test_scaled_clip(app);
        test_destination_alpha(app);
        check("parser-allocations-released", browser_parser_live_allocations() == 0);
        snapshot(app);
        g_app = nullptr;
        xapi_CloseWindow(app.window_);
    }
    catch (const std::exception &error)
    {
        ++failures;
        xapi_OutputSerial(const_cast<char *>(error.what()));
    }
    catch (...) { ++failures; }
    char message[128];
    std::snprintf(message, sizeof(message), "BROWSER_ALPHA COMPLETE failures=%u\n", failures);
    xapi_OutputSerial(message);
    return failures ? 1 : 0;
}
