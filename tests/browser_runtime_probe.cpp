// Real browser implementation and real XAPI, loaded only into a cloned image.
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
#include <memory>
#include <string>
#include <vector>

#define BROWSER_APP_TESTING
#define private public
#include "../user/browser/browser_app.cpp"
#undef private

#ifndef BROWSER_PROBE_PORT
#error BROWSER_PROBE_PORT is required
#endif

namespace
{
unsigned int failures;

void check(const char *name, bool ok)
{
    char message[220];
    std::snprintf(message, sizeof(message), "BROWSER_RUNTIME %s %s\n", ok ? "PASS" : "FAIL", name);
    xapi_OutputSerial(message);
    if (!ok) ++failures;
}

std::string origin()
{
    return "http://10.0.2.2:" + std::to_string(BROWSER_PROBE_PORT);
}

__attribute__((noinline)) void throw_runtime_probe()
{
    throw 42;
}

void snapshot(BrowserApp &app, const char *name)
{
    if (app.need_redraw_) app.render();
    char message[128];
    std::snprintf(message, sizeof(message), "BROWSER_RUNTIME SNAPSHOT %s\n", name);
    xapi_OutputSerial(message);
    // Give the host monitor enough time to capture this exact rendered state.
    for (unsigned int i = 0; i < 30; ++i) xapi_Sleep(100);
}

void tick(BrowserApp &app)
{
    app.drain_messages();
    if (app.load_pending_) app.load_current_url();
    app.pump_resources();
    if (app.need_redraw_) app.render();
    xapi_Sleep(1);
}

void settle(BrowserApp &app, unsigned int timeout = 15000)
{
    const auto started = browser_http_now_ms();
    while ((app.resources_pending() || app.load_pending_) && browser_http_now_ms() - started < timeout) tick(app);
    if (app.resources_pending() || app.load_pending_) check("resource-queue-settled", false);
}

void load(BrowserApp &app, const std::string &url)
{
    app.navigate_to(url);
    if (app.load_pending_) app.load_current_url();
    app.drain_messages();
    if (app.need_redraw_) app.render();
    settle(app);
}

void enter_address(BrowserApp &app, const std::string &url)
{
    const auto field = app.chrome_layout().address_text;
    app.enqueue_message(MSG_LBUTTON, field.x + 12, field.y + 12);
    for (char ch : url) app.enqueue_message(MSG_CHAR, 0, static_cast<unsigned char>(ch));
    app.enqueue_message(MSG_SPCHAR, 0, '\n');
    app.drain_messages();
}

void wait_for_shortcut(BrowserApp &app, const char *name)
{
    char message[128];
    std::snprintf(message, sizeof(message), "BROWSER_RUNTIME KEY %s\n", name);
    xapi_OutputSerial(message);
    const auto begin = browser_http_now_ms();
    while (browser_http_now_ms() - begin < 1800) tick(app);
}

void check_modern_chrome(BrowserApp &app)
{
    using browser_ui::Rect;
    const auto document = app.document_;
    const auto text = app.page_text_;
    app.input_mode_ = BrowserInputMode::None;
    app.update_ime_context();
    wait_for_shortcut(app, "ctrl-f");
    check("native-ctrl-f-opens-find", app.find_visible_ && app.input_mode_ == BrowserInputMode::Find);
    check("shortcut-does-not-type-f", app.find_len_ == 0);
    std::strcpy(app.find_input_, "needle");
    app.find_len_ = app.find_cursor_ = app.find_anchor_ = 6;
    app.update_find_matches();
    app.render();
    check("find-overlay-uses-real-match-count", app.find_match_count_ == 4);
    snapshot(app, "chrome-find");
    const auto menu = app.chrome_layout().menu;
    app.process_pointer_click(menu.x + 16, menu.y + 16);
    check("menu-closes-find-overlay", !app.find_visible_ && app.popup_ == BrowserPopup::Menu);
    snapshot(app, "chrome-menu");
    constexpr int sample_width = 600, sample_height = 250;
    std::vector<XCOLORA> before(sample_width * sample_height), after(before.size());
    const auto read_page = [&](std::vector<XCOLORA> &pixels) {
        xapi_ReadBufferA(app.window_, 0, app.content_y(), sample_width, sample_height, pixels.data());
    };
    read_page(before);
    const auto ink = std::count_if(before.begin(), before.end(), [](const auto &p) {
        return p.Red < 230 || p.Green < 230 || p.Blue < 230;
    });
    check("theme-sample-includes-visible-page-text", ink > 1000 && ink < sample_width * sample_height / 2);
    const auto toggle = app.control_rect(BrowserCommand::ToggleTheme);
    app.process_pointer_click(toggle.x + 30, toggle.y + 12);
    app.render();
    read_page(after);
    check("theme-toggles-without-changing-document", app.dark_theme_ && app.document_ == document &&
          app.page_text_ == text && std::memcmp(before.data(), after.data(), before.size() * sizeof(XCOLORA)) == 0);
    app.invalidate_all(); app.render();
    read_page(after);
    check("full-repaint-retains-page-text-in-dark-theme",
          std::memcmp(before.data(), after.data(), before.size() * sizeof(XCOLORA)) == 0);
    snapshot(app, "chrome-dark");
    app.execute_command(BrowserCommand::ToggleTheme);
    app.render();
}

BrowserFetchResult cancel_retry(BrowserApp &app, bool switch_address)
{
    const auto resource = origin() + (switch_address ? "/retry-switch" : "/retry-stop");
    app.navigate_to(origin() + (switch_address ? "/retry-controls?switch" : "/retry-controls?stop"));
    app.load_current_url();
    app.render();
    const auto began = browser_http_now_ms();
    while (app.network_notice_.find("2/3") == std::string::npos && browser_http_now_ms() - began < 5000) tick(app);
    const bool visible = app.network_notice_.find("2/3") != std::string::npos &&
        app.network_notice_.find(browser_fetch_error_message(-104, 0,
            g_browser_language)) != std::string::npos;
    if (!switch_address)
    {
        app.render();
        xapi_OutputSerial(const_cast<char *>("BROWSER_RUNTIME SNAPSHOT retry-wait\n"));
    }
    const auto waiting = browser_http_now_ms();
    while (browser_http_now_ms() - waiting < 750) tick(app);
    if (switch_address) enter_address(app, origin() + "/retry-target");
    else
    {
        app.enqueue_message(MSG_LBUTTON, app.chrome_layout().reload.x + 16, app.chrome_layout().reload.y + 16);
        app.drain_messages();
    }
    BrowserFetchResult result;
    if (const auto *job = app.resource_jobs_.find(resource)) result = job->response;
    check(switch_address ? "address-change-cancels-retry-wait" : "stop-cancels-retry-wait",
          result.cancelled && !app.resource_jobs_.active());
    check(switch_address ? "address-change-wait-remains-responsive" : "stop-wait-remains-responsive",
          browser_http_now_ms() - waiting < 1500);
    check(switch_address ? "address-change-real-countdown-visible" : "stop-real-countdown-visible",
          visible);
    return result;
}

float marker_y(const BrowserApp &app, const char *text)
{
    const auto offset = app.page_text_.find(text);
    for (const auto &run : app.text_runs_)
        if (run.offset >= offset) return run.box.y;
    return -1;
}

void progressive(BrowserApp &app)
{
    app.navigate_to(origin() + "/progressive");
    const auto started = browser_http_now_ms();
    app.load_current_url();
    app.render();
    const float before = marker_y(app, "After intrinsic image");
    bool queued_only = true;
    for (const auto &job : app.resource_jobs_.jobs_)
        if (job->kind & BrowserImage) queued_only = queued_only && !job->task && !job->finished;
    check("first-paint-before-image-io", app.document_ && queued_only && !app.resource_jobs_.active() &&
          app.page_text_.find("Visible before images finish") != std::string::npos);
    check("classic-script-write-before-paint", app.page_text_.find("Classic literal write") != std::string::npos);
    check("deferred-script-waits-for-outer-pump", app.page_text_.find("Deferred literal write") == std::string::npos);
    check("first-paint-does-not-wait-for-slow-tail", browser_http_now_ms() - started < 3000);
    snapshot(app, "progressive-first");
    unsigned peak = 0;
    const auto settling = browser_http_now_ms();
    while (app.resources_pending() && browser_http_now_ms() - settling < 15000)
    {
        tick(app);
        peak = std::max(peak, app.resource_jobs_.active());
    }
    check("cooperative-four-request-bound", peak == 4 && !app.resources_pending());
    check("deferred-literal-write-applied", app.page_text_.find("Deferred literal write") != std::string::npos &&
          app.page_text_.find("module must not execute") == std::string::npos);
    check("intrinsic-image-completion-reflows", before >= 0 && marker_y(app, "After intrinsic image") > before + 80);
    unsigned decoded = 0;
    for (const auto &image : app.image_cache_)
        if (image.url.find("/progressive-image/") != std::string::npos && !image.failed) ++decoded;
    check("progressive-images-decoded", decoded == 9 && browser_parser_live_allocations() == 0);
}

void lazy_controls(BrowserApp &app, bool switch_address)
{
    app.navigate_to(origin() + (switch_address ? "/lazy-page?switch" : "/lazy-page?stop"));
    app.load_current_url();
    app.render();
    const auto started = browser_http_now_ms();
    while (browser_http_now_ms() - started < 250) tick(app);
    check(switch_address ? "lazy-navigation-has-active-request" : "lazy-stop-has-active-request",
          app.resource_jobs_.active() > 0 && !app.loading_);
    const auto cancelled = browser_http_now_ms();
    if (switch_address) enter_address(app, origin() + "/retry-target");
    else
    {
        app.enqueue_message(MSG_LBUTTON, app.chrome_layout().reload.x + 16, app.chrome_layout().reload.y + 16);
        app.drain_messages();
    }
    check(switch_address ? "navigation-cancels-lazy-request" : "stop-cancels-native-request",
          !app.resource_jobs_.active() && browser_http_now_ms() - cancelled < 1500);
    if (switch_address)
    {
        if (app.load_pending_) app.load_current_url();
        app.render();
        const auto wait = browser_http_now_ms();
        while (browser_http_now_ms() - wait < 2200) tick(app);
        bool no_old_image = true;
        for (const auto &image : app.image_cache_)
            no_old_image = no_old_image && image.url.find("/slow-image/switch.svg") == std::string::npos;
        check("late-old-resource-cannot-replace-new-navigation", app.current_url_ == origin() + "/retry-target" &&
              app.page_text_.find("retry recovered page") != std::string::npos && no_old_image);
    }
    else check("stop-finishes-promptly", app.cancelled_ && !app.resources_pending());
}

int probe()
{
    bool caught = false;
    try { throw_runtime_probe(); }
    catch (int value) { caught = value == 42; }
    check("cxx-exception-unwind", caught);
    BrowserDecodedImage guarded;
    std::string decode_error;
    const unsigned long long image_started = browser_http_now_ms();
    const bool huge_svg = browser_decode_image(
        "<svg width='10' height='10'><rect width='5' height='5' transform='rotate(1e20)'/></svg>",
        "image/svg+xml", guarded, decode_error);
    check("svg-huge-angle-bounded", browser_http_now_ms() - image_started < 3000 && (!huge_svg || !guarded.empty()));
    check("malformed-image-rejected", !browser_decode_image("not an image", "image/png", guarded, decode_error));
    BrowserApp app;
    app.initialize_window();
    check("real-window-created", app.window_ != 0);
    check("modern-toolbar-is-56-pixels", app.content_y() == 56 && !app.find_visible_);
    check("start-page-does-not-request-a-website", app.current_url_.empty() && app.input_len_ == 0 && !app.load_pending_);
    snapshot(app, "start-page");
    app.input_mode_ = BrowserInputMode::None;
    app.update_ime_context();
    wait_for_shortcut(app, "ctrl-l");
    check("native-ctrl-l-focuses-address", app.input_mode_ == BrowserInputMode::Url && app.input_len_ == 0);
    bool network_ready = false;
    for (unsigned int attempt = 0; attempt < 40 && !network_ready; ++attempt)
    {
        BrowserFetchResult response = browser_fetch_url(origin() + "/ready");
        network_ready = response.ok;
        if (!network_ready) xapi_Sleep(250);
    }
    check("network-ready", network_ready);
    if (!network_ready) return 1;

    browser_http_close_idle();
    const auto pooled_first = browser_fetch_url(origin() + "/pool-first");
    const auto pooled_second = browser_fetch_url(origin() + "/pool-second");
    check("native-persistent-http-pages", pooled_first.ok && pooled_second.ok && pooled_second.body == "pool body");

    load(app, origin() + "/redirect");
    check("redirect-final-port-query", app.current_url_ == origin() + "/page?via=redirect");
    check("html-document-and-visible-text", app.document_ && app.page_text_.find("Browser regression") != std::string::npos);
    check("relative-base-url", app.base_url_ == origin() + "/assets/");
    check("base-does-not-replace-history", !app.history_.empty() && app.history_.back() == app.current_url_);
    check("external-css-fetched", app.find_cached_resource(origin() + "/assets/style.css") != nullptr);
    check("svg-image-decoded", !app.image_cache_.empty() && app.image_cache_.front().image.width == 16);
    check("parser-released-after-render", browser_parser_live_allocations() == 0);
    check("reload-version-one", app.page_text_.find("version-1") != std::string::npos);
    snapshot(app, "page-top");
    check_modern_chrome(app);

    std::vector<XCOLORA> outside_before(64 * 8), outside_after(outside_before.size());
    std::vector<XCOLORA> inside_before(64 * 20), inside_after(inside_before.size());
    const unsigned int clip_x = static_cast<unsigned int>(app.content_x() + 30);
    const unsigned int clip_y = static_cast<unsigned int>(app.content_y());
    xapi_ReadBufferA(app.window_, clip_x, clip_y - 8, 64, 8, outside_before.data());
    xapi_ReadBufferA(app.window_, clip_x, clip_y, 64, 20, inside_before.data());
    litehtml::font_description font_description;
    font_description.size = 16;
    litehtml::font_metrics font_metrics;
    const auto font = app.container_.create_font(font_description, nullptr, &font_metrics);
    app.container_.begin_draw(litehtml::position(app.content_x(), app.content_y(), app.content_width(), app.content_height()));
    app.container_.draw_text(app.window_, "MMMM", font, litehtml::web_color(255, 0, 0),
                             litehtml::position(clip_x, clip_y - 8, 64, 20));
    app.container_.end_draw();
    app.container_.delete_font(font);
    xapi_ReadBufferA(app.window_, clip_x, clip_y - 8, 64, 8, outside_after.data());
    xapi_ReadBufferA(app.window_, clip_x, clip_y, 64, 20, inside_after.data());
    check("text-clips-outside-pixels", !std::memcmp(outside_before.data(), outside_after.data(), outside_before.size() * sizeof(XCOLORA)));
    check("text-draws-visible-fragment", std::memcmp(inside_before.data(), inside_after.data(), inside_before.size() * sizeof(XCOLORA)) != 0);
    app.invalidate_content();
    app.render();

    std::strcpy(app.find_input_, "needle");
    app.find_len_ = 6;
    app.update_find_matches();
    check("find-four-matches", app.find_match_count_ == 4);
    bool traversal = true;
    for (int i = 0; i < 5; ++i)
    {
        app.find_next(1);
        traversal = traversal && app.find_match_index_ == i % 4;
    }
    check("find-traversal-wraps", traversal);
    app.find_next(-1);
    check("find-scrolls-html", app.find_match_index_ == 3 && app.scroll_y_ > 0);

    app.reload_current();
    app.load_current_url();
    if (app.need_redraw_) app.render();
    settle(app);
    check("reload-requests-new-content", app.page_text_.find("version-2") != std::string::npos);
    check("reload-keeps-page-address", app.current_url_ == origin() + "/page?via=redirect");
    app.navigate_to(app.current_url_ + "#tail");
    check("fragment-local-navigation", !app.load_pending_ && app.scroll_y_ > 0);
    app.scroll_y_ = std::max(0, app.scroll_content_height() - app.content_height());
    app.invalidate_content();
    app.render();
    XCOLORA pixel {};
    xapi_ReadBufferA(app.window_, app.content_x() + 30, app.content_y() + app.content_height() - 15, 1, 1, &pixel);
    check("bottom-content-not-clipped", pixel.Red == 0 && pixel.Green == 170 && pixel.Blue == 68);
    snapshot(app, "page-bottom");

    load(app, origin() + "?query=one#fragment");
    check("root-query-host-parsed", app.document_ && app.page_text_.find("root query") != std::string::npos);
    load(app, origin() + "/truncated");
    check("truncated-response-rejected", !app.document_ && !app.page_text_.empty() && !app.network_notice_.empty());

    load(app, origin() + "/retry-once");
    check("retry-once-recovers-real-page", app.document_ && app.page_text_.find("retry recovered page") != std::string::npos);
    check("retry-success-clears-notice", app.network_notice_.empty());
    load(app, origin() + "/retry-exhaust");
    check("retry-limit-visible-error", !app.document_ && !app.text_lines_.empty() &&
          app.page_text_.find(g_browser_language == XJ380_LANGUAGE_EN_US ? "Attempts: 3" : "尝试次数：3") != std::string::npos &&
          app.page_text_.find(browser_fetch_error_message(-104, 0, g_browser_language)) != std::string::npos);
    check("retry-error-full-width-notice", !app.network_notice_.empty() &&
          app.network_notice_.find('3') != std::string::npos);
    snapshot(app, "retry-error");
    app.reload_current();
    app.load_current_url();
    app.drain_messages();
    if (app.need_redraw_) app.render();
    check("manual-reload-after-exhaustion", app.document_ &&
          app.page_text_.find("retry recovered page") != std::string::npos && app.network_notice_.empty());
    cancel_retry(app, false);
    cancel_retry(app, true);
    check("address-change-queued-during-wait", app.load_pending_ && app.pending_url_ == origin() + "/retry-target");
    if (app.load_pending_) app.load_current_url();
    app.drain_messages();
    if (app.need_redraw_) app.render();
    check("new-address-loads-after-retry-cancel", app.current_url_ == origin() + "/retry-target" && app.document_ &&
          app.page_text_.find("retry recovered page") != std::string::npos);

    progressive(app);
    load(app, origin() + "/partial");
    check("failed-image-keeps-real-page", app.document_ && !app.page_failed_ && app.resource_failed_ &&
          app.notice_visible() && app.page_text_.find("text remains usable") != std::string::npos);
    const auto details = app.control_rect(BrowserCommand::ResourceInfo);
    app.process_pointer_click(details.x + 20, details.y + 12);
    check("resource-failure-details-open", app.popup_ == BrowserPopup::ResourceInfo &&
          app.resource_error_.find("404") != std::string::npos);
    snapshot(app, "partial-page");
    app.close_chrome_popup();
    lazy_controls(app, false);
    lazy_controls(app, true);

    bool parser_clean = true;
    for (unsigned int i = 0; i < 20; ++i)
    {
        load(app, "data:text/html,<html><body><p>repeated parse</p><table><tr><td>cell</td></tr></table></body></html>");
        parser_clean = parser_clean && app.document_ && browser_parser_live_allocations() == 0;
    }
    check("twenty-navigation-parser-baseline", parser_clean);
    load(app, origin() + "/page");
    check("navigation-after-cancel", app.document_ && app.page_text_.find("Browser regression") != std::string::npos);
    snapshot(app, "final-page");
    browser_http_close_idle();
    g_app = nullptr;
    xapi_CloseWindow(app.window_);
    return failures ? 1 : 0;
}
} // namespace

extern "C" int browser_runtime_probe(int, char **, char **) asm("_Z4mainiPPcS0_");
extern "C" int browser_runtime_probe(int, char **, char **)
{
    try
    {
        probe();
    }
    catch (const std::exception &error)
    {
        ++failures;
        xapi_OutputSerial(const_cast<char *>(error.what()));
    }
    catch (...)
    {
        ++failures;
        xapi_OutputSerial(const_cast<char *>("BROWSER_RUNTIME unknown exception\n"));
    }
    char message[128];
    std::snprintf(message, sizeof(message), "BROWSER_RUNTIME COMPLETE failures=%u\n", failures);
    xapi_OutputSerial(message);
    return failures ? 1 : 0;
}
