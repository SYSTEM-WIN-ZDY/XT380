// Drive production controls, layout, XAPI clipboard/IME and HTTP in a cloned image.
#include "browser_fetch.h"
#include "browser_http_bridge.h"
#include "browser_image_decode.h"
#include "browser_platform.h"
#include "browser_events.h"
#include "browser_parser_memory.h"
#include "../user/xapi/heap_bins.h"
#include <litehtml.h>
#include <litehtml/url.h>
#include <litehtml/render_item.h>
#include "../include/xapi_json.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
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

#ifndef BROWSER_FORMS_PORT
#error BROWSER_FORMS_PORT is required
#endif

static XImeContext last_form_ime {};
extern "C" unsigned long long xapi_UserLogin(char *username, char *password);
extern "C" std::uint64_t enter_syscall(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t,
                                      std::uint64_t, std::uint64_t, std::uint64_t);
extern "C" std::uintptr_t __stack_chk_guard;
// Exact public prototype from third_party/mbedtls-src/include/mbedtls/sha256.h.
// The production browser link already supplies this implementation.
extern "C" int mbedtls_sha256(const unsigned char *, std::size_t, unsigned char *, int);
extern "C" int xapi_browser_heap_stats(xapi_heap::Statistics *) __attribute__((weak));
extern "C" XImeResult __real_xapi_ImeSetContext(const XImeContext *context);
extern "C" XImeResult __wrap_xapi_ImeSetContext(const XImeContext *context)
{
    if (context != nullptr) last_form_ime = *context;
    return __real_xapi_ImeSetContext(context);
}

#ifdef BROWSER_FORMS_LIVE_GRID
static unsigned int grid_next_window_width;
static unsigned int grid_next_window_height;
extern "C" void __real_xapi_CreateWindow(HDLE *handle, XWINDOW *window);
extern "C" void __wrap_xapi_CreateWindow(HDLE *handle, XWINDOW *window)
{
    if (window && grid_next_window_width)
    {
        XWINDOW actual = *window;
        actual.width = grid_next_window_width;
        actual.height = grid_next_window_height;
        grid_next_window_width = grid_next_window_height = 0;
        __real_xapi_CreateWindow(handle, &actual);
    }
    else __real_xapi_CreateWindow(handle, window);
}
#endif

namespace
{
unsigned int failures;
const std::string query = "星际工作室 +&";
void check(const char *name, bool ok);

struct ProbeTlsPod
{
    unsigned long long first, second;
};
alignas(64) thread_local volatile ProbeTlsPod probe_tls_initialized {0x584a544c53505242ULL, 0x123456789abcdef0ULL};
alignas(64) thread_local volatile ProbeTlsPod probe_tls_zero {};

void native_tls_probe()
{
    // Volatile POD reads test the final probe ELF's actual .tdata/.tbss image,
    // rather than letting the compiler substitute the initializer constants.
    unsigned long long self = 0, guard = 0;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(self));
    __asm__ volatile("movq %%fs:0x28, %0" : "=r"(guard));
    // SYS_ARCH_PRCTL / ARCH_GET_FS, matching the production startup's wrapper.
    const auto actual_fs = enter_syscall(158, 0x1003, 0, 0, 0, 0, 0);
    const auto data = reinterpret_cast<std::uintptr_t>(&probe_tls_initialized);
    const auto zero = reinterpret_cast<std::uintptr_t>(&probe_tls_zero);
    char message[400];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS TLS data=%llx zero=%llx FS=%llx self=%llx guard=%llx initialized=%llx,%llx tbss=%llx,%llx\n",
                  static_cast<unsigned long long>(data), static_cast<unsigned long long>(zero),
                  static_cast<unsigned long long>(actual_fs), self, guard, probe_tls_initialized.first,
                  probe_tls_initialized.second, probe_tls_zero.first, probe_tls_zero.second);
    xapi_OutputSerial(message);
    const bool okay = probe_tls_initialized.first == 0x584a544c53505242ULL &&
        probe_tls_initialized.second == 0x123456789abcdef0ULL && !probe_tls_zero.first && !probe_tls_zero.second &&
        data % 64 == 0 && zero % 64 == 0 && self == actual_fs && self && guard == __stack_chk_guard &&
        data < self && zero < self && self - data < 1024 * 1024 && self - zero < 1024 * 1024;
    check("native-tls-initialized-zero-alignment-self-and-stack-guard", okay);
}

void sample_heap(BrowserApp &app, const char *stage, bool force = false)
{
    static unsigned long long last = 0;
    const auto now = browser_http_now_ms();
    if (!force && now >= last && now - last < 5000) return;
    last = now;
    xapi_heap::Statistics native {};
    const bool available = xapi_browser_heap_stats && xapi_browser_heap_stats(&native) == 0;
    const auto vm = app.script_runtime_ ? app.script_runtime_->memory_statistics() : BrowserScriptMemoryStatistics {};
    char message[640];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS HEAP stage=%s native=%u committed=%llu live=%llu peak=%llu allocations=%llu vm=%llu vm-peak=%llu vm-failures=%llu collections=%llu gc-before=%llu gc-after=%llu\n",
                  stage, available, static_cast<unsigned long long>(native.committed_bytes),
                  static_cast<unsigned long long>(native.live_bytes), static_cast<unsigned long long>(native.peak_live_bytes),
                  static_cast<unsigned long long>(native.live_allocations),
                  static_cast<unsigned long long>(vm.used), static_cast<unsigned long long>(vm.peak),
                  static_cast<unsigned long long>(vm.allocation_failures), static_cast<unsigned long long>(vm.collections),
                  static_cast<unsigned long long>(vm.last_collection_before), static_cast<unsigned long long>(vm.last_collection_after));
    xapi_OutputSerial(message);
}

void check(const char *name, bool ok)
{
    char message[240];
    std::snprintf(message, sizeof(message), "BROWSER_FORMS %s %s\n", ok ? "PASS" : "FAIL", name);
    xapi_OutputSerial(message);
    if (!ok) ++failures;
}

std::string origin()
{
    return "http://10.0.2.2:" + std::to_string(BROWSER_FORMS_PORT);
}

void tick(BrowserApp &app)
{
    sample_heap(app, "tick");
    app.drain_messages();
    if (app.load_pending_)
    {
        sample_heap(app, "native-load-begin", true);
        app.load_current_url();
        sample_heap(app, "native-load-end", true);
    }
    app.pump_resources();
    if (app.need_redraw_) app.render();
    xapi_Sleep(1);
}

void settle(BrowserApp &app, bool record_local = true)
{
    const auto begin = browser_http_now_ms();
    const unsigned long long budget = record_local ? 15000 : 120000;
    while ((app.load_pending_ || app.resources_pending() ||
            (!record_local && app.script_runtime_ && !app.script_dom_ready_)) &&
           browser_http_now_ms() - begin < budget) tick(app);
    app.drain_messages();
    if (app.need_redraw_) app.render();
    const bool settled = !app.loading_ && !app.load_pending_ && !app.resources_pending();
    if (record_local) check("navigation-settled", settled);
    else
    {
        char message[160];
        std::snprintf(message, sizeof(message), "BROWSER_FORMS LIVE %s\n",
                      settled ? "navigation-settled" : "resource-wait-timeout");
        xapi_OutputSerial(message);
    }
}

void load(BrowserApp &app, const std::string &url, bool record_local = true)
{
    sample_heap(app, "load-begin", true);
    app.navigate_to(url);
    settle(app, record_local);
    sample_heap(app, "load-end", true);
}

void snapshot(BrowserApp &app, const char *name)
{
    if (app.need_redraw_) app.render();
    char message[160];
    std::snprintf(message, sizeof(message), "BROWSER_FORMS SNAPSHOT %s\n", name);
    xapi_OutputSerial(message);
    // The host captures the composed display while the guest holds this page.
    for (unsigned int i = 0; i < 25; ++i) xapi_Sleep(100);
}

litehtml::element::ptr element(BrowserApp &app, const char *selector)
{
    return app.document_ && app.document_->root() ? app.document_->root()->select_one(selector) : nullptr;
}

std::string value(BrowserApp &app, const char *selector = "#kw")
{
    const auto control = element(app, selector);
    return control ? control->get_attr("value", "") : std::string();
}

std::string text(BrowserApp &app, const char *selector)
{
    std::string result;
    if (const auto node = element(app, selector)) node->get_text(result);
    return result;
}

bool visible_click_box(const litehtml::element::ptr &control, litehtml::position &box)
{
    if (!control) return false;
    // Inline anchors can have no box of their own; their laid out text is the
    // actual hit target and still routes through the anchor's normal event path.
    std::vector<litehtml::element::ptr> pending {control};
    while (!pending.empty())
    {
        const auto node = pending.back();
        pending.pop_back();
        if (browser_form_visible(node)) { box = node->get_placement(); return true; }
        pending.insert(pending.end(), node->children().begin(), node->children().end());
    }
    return false;
}

bool click_element(BrowserApp &app, const litehtml::element::ptr &control, const char *before_click_snapshot = nullptr,
                   const litehtml::element::ptr &geometry = nullptr)
{
    litehtml::position box;
    if (!visible_click_box(geometry ? geometry : control, box))
    {
        check("control-has-visible-layout", false);
        return false;
    }
    // The native resource notice overlays the top of the page; content_y()
    // deliberately stays at the toolbar edge. Keep the actual hit point below
    // that overlay instead of scrolling an anchor under its dismiss button.
    const auto chrome = app.chrome_layout();
    const int obscured_top = app.notice_visible() ? std::max(0, chrome.banner.bottom() - app.content_y()) + 16 : 0;
    if (box.y < app.scroll_y_ + obscured_top || box.bottom() >= app.scroll_y_ + app.content_height())
    {
        const int center = std::max(obscured_top + 20,
                                    (app.content_height() + obscured_top - static_cast<int>(box.height)) / 2);
        app.scroll_y_ = std::max(0, static_cast<int>(box.y) - center);
        app.clamp_scroll();
        app.invalidate_content();
        app.render();
    }
    const int x = app.content_x() + static_cast<int>(box.x + box.width / 2);
    const int y = app.content_y() + static_cast<int>(box.y + box.height / 2) - app.scroll_y_;
    if (app.notice_visible() && app.chrome_layout().banner.contains(x, y))
    {
        check("test-click-target-unobscured-by-native-notice", false);
        return false;
    }
    app.enqueue_message(MSG_MOVE, x, y);
    app.drain_messages();
    auto hit = app.document_ ? app.document_->get_over_element() : nullptr;
    const auto actual = hit;
    while (hit && hit != control) hit = hit->parent();
    char hit_message[480];
    std::snprintf(hit_message, sizeof(hit_message),
                  "BROWSER_FORMS CLICK x=%d y=%d intended=%s actual=%s matched=%u href=%s\n", x, y,
                  control->get_tagName(), actual && actual->get_tagName() ? actual->get_tagName() : "none", bool(hit),
                  shorten_url_for_log(control->get_attr("href", "")).c_str());
    xapi_OutputSerial(hit_message);
    const auto actual_box = actual ? actual->get_placement() : litehtml::position();
    std::snprintf(hit_message, sizeof(hit_message),
                  "BROWSER_FORMS CLICK_TARGET actual-id=%.48s class=%.80s box=%d,%d,%d,%d href=%s\n",
                  actual ? actual->get_attr("id", "") : "", actual ? actual->get_attr("class", "") : "",
                  static_cast<int>(actual_box.x), static_cast<int>(actual_box.y), static_cast<int>(actual_box.width),
                  static_cast<int>(actual_box.height), actual ? shorten_url_for_log(actual->get_attr("href", "")).c_str() : "");
    xapi_OutputSerial(hit_message);
    if (!hit) { check("test-click-hit-intended-native-element", false); return false; }
    if (before_click_snapshot) snapshot(app, before_click_snapshot);
    app.enqueue_message(MSG_LBUTTON, x, y);
    app.drain_messages();
    return true;
}

bool click(BrowserApp &app, const char *selector)
{
    const auto control = element(app, selector);
    if (!control) { check(selector, false); return false; }
    return click_element(app, control);
}

void type_utf8(BrowserApp &app, const std::string &text)
{
    for (std::size_t offset = 0; offset < text.size();)
    {
        const auto bytes = ime_utf8_scalar_bytes(text.data() + offset, text.size() - offset);
        if (!bytes) { check("test-input-is-valid-utf8", false); return; }
        unsigned long long packed = 0;
        std::memcpy(&packed, text.data() + offset, bytes);
        // Identical packed UTF-8 character message used for committed IME text.
        app.enqueue_message(MSG_CHAR, 0, packed);
        offset += bytes;
    }
    app.drain_messages();
}

void select_all(BrowserApp &app)
{
    app.enqueue_message(MSG_KEYDOWN, 0, BROWSER_KEY_HOME);
    app.enqueue_message(MSG_KEYDOWN, 0, BROWSER_KEY_SHIFT);
    app.enqueue_message(MSG_KEYDOWN, 0, BROWSER_KEY_END);
    app.enqueue_message(MSG_KEYUP, 0, BROWSER_KEY_SHIFT);
    app.drain_messages();
}

#ifdef BROWSER_FORMS_LIVE_MODULES
bool modules_wait(BrowserApp &app, const char *phase, const std::function<bool()> &ready,
                  unsigned long long budget = 15000)
{
    const auto started = browser_http_now_ms();
    do
    {
        tick(app);
        if (ready()) return true;
    } while (browser_http_now_ms() - started < budget);
    char message[320];
    std::snprintf(message, sizeof(message), "BROWSER_FORMS MODULES wait-timeout phase=%s url=%s\n", phase,
                  shorten_url_for_log(app.current_url_).c_str());
    xapi_OutputSerial(message);
    return false;
}

void local_module_probe(BrowserApp &app)
{
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MODULES FIXTURE begin\n"));
    load(app, origin() + "/modules/");
    const bool ready = modules_wait(app, "fixture-entry", [&] {
        return text(app, "#module-ready") == "ES module ready:true:0:0:1";
    });
    check("module-native-static-import-reexport-and-strict-scope", ready);
    snapshot(app, "modules-fixture");
    if (ready)
    {
        // The actual native button invokes its original module listener. That
        // listener waits for a real dynamic stylesheet before importing twice.
        const auto original_document = app.document_;
        const auto original_runtime = app.script_runtime_.get();
        const auto original_serial = app.document_serial_;
        const bool clicked = click(app, "#module-open");
        const bool dynamic = clicked && modules_wait(app, "fixture-dynamic", [&] {
            return text(app, "#module-result") == "Dynamic module:1:1:1:true:1";
        });
        check("module-native-click-dynamic-import-live-binding-and-cache", dynamic);
        const auto card = element(app, "#module-card");
        const auto box = card ? card->get_placement() : litehtml::position();
        const auto *css = app.find_cached_resource(origin() + "/modules/route.css");
        const bool stylesheet = css && css->ok && css->status_code == 200 && card &&
            box.width >= 319 && box.width <= 321 && box.height >= 47 && box.height <= 49;
        check("module-native-dynamic-stylesheet-applied-before-load", stylesheet);
        const bool same_document = original_document == app.document_ && original_runtime == app.script_runtime_.get() &&
            original_serial == app.document_serial_ && app.current_url_ == origin() + "/modules/";
        check("module-native-dynamic-import-preserves-document", same_document);
        snapshot(app, "modules-fixture-route");
        if (dynamic && stylesheet && same_document)
            xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MODULES fixture-complete\n"));
    }
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MODULES FIXTURE end\n"));
}
#endif

void edit_and_paste(BrowserApp &app)
{
    click(app, "#kw");
    const auto box = element(app, "#kw")->get_placement();
    check("page-input-registers-native-ime", last_form_ime.window == app.window_ &&
          last_form_ime.control > 2 && (last_form_ime.flags & XIME_CONTEXT_ENABLED) &&
          last_form_ime.caret_x >= box.x && last_form_ime.caret_x < box.right() &&
          last_form_ime.caret_y >= app.content_y() && last_form_ime.caret_y < app.window_height_);
    type_utf8(app, "星际测试");
    check("chinese-commit-to-page-input", value(app) == "星际测试");
    app.enqueue_message(MSG_SPCHAR, 0, '\b');
    app.drain_messages();
    check("backspace-removes-one-unicode-scalar", value(app) == "星际测");
    select_all(app);
    type_utf8(app, "星际工作室");
    check("shift-selection-replaces-chinese-text", value(app) == "星际工作室");

    // Exercise the kernel clipboard request and actual MSG_PASTE delivery.
    select_all(app);
    const auto revision = xapi_ClipboardSetText(query.data(), query.size());
    const auto requested = xapi_RequestPaste(app.window_, last_form_ime.control);
    char clipboard_state[240];
    std::snprintf(clipboard_state, sizeof(clipboard_state),
                  "BROWSER_FORMS CLIPBOARD revision=%lld request=%lld window=%llu control=%llu\n",
                  static_cast<long long>(revision), static_cast<long long>(requested), app.window_,
                  static_cast<unsigned long long>(last_form_ime.control));
    xapi_OutputSerial(clipboard_state);
    check("native-clipboard-paste-request", revision >= 0 && requested >= 0);
    const auto started = browser_http_now_ms();
    while (value(app) != query && browser_http_now_ms() - started < 2500) tick(app);
    check("native-paste-preserves-chinese-and-url-specials", value(app) == query);
    if (value(app) != query)
    {
        // Keep the clipboard failure above, then independently exercise the
        // remaining navigation checks through the regular character messages.
        select_all(app);
        type_utf8(app, query);
    }
    snapshot(app, "forms-input");
}

void local_probe(BrowserApp &app)
{
    bool ready = false;
    for (unsigned int attempt = 0; attempt < 60 && !ready; ++attempt)
    {
        const auto response = browser_fetch_url(origin() + "/ready");
        ready = response.ok;
        if (!ready) xapi_Sleep(250);
    }
    check("network-ready", ready);
    if (!ready) return;
    load(app, origin() + "/");
    check("search-form-visible", bool(element(app, "#kw")) && bool(element(app, "#su")));
    if (!element(app, "#kw")) return;
    edit_and_paste(app);

    app.enqueue_message(MSG_SPCHAR, 0, '\n');
    app.drain_messages();
    check("enter-submits-get-navigation", app.load_pending_);
    settle(app);
    check("redirect-cookie-search-results", app.current_url_.find(origin() + "/results?") == 0 &&
          app.page_text_.find("Search results page 1") != std::string::npos && value(app) == query);
    snapshot(app, "forms-results");
    if (click(app, "#result")) settle(app);
    check("result-link-opens-article", app.current_url_ == origin() + "/article" &&
          app.page_text_.find("Article opened") != std::string::npos);
    snapshot(app, "forms-article");
    app.execute_command(BrowserCommand::Back);
    settle(app);
    check("back-restores-results-query", app.page_text_.find("Search results page 1") != std::string::npos &&
          value(app) == query);
    if (click(app, "#next")) settle(app);
    check("pagination-opens-second-results-page", app.current_url_.find("pn=10") != std::string::npos &&
          app.page_text_.find("Search results page 2") != std::string::npos && value(app) == query);
    snapshot(app, "forms-page-two");

    app.execute_command(BrowserCommand::Back);
    settle(app);
    app.execute_command(BrowserCommand::Back);
    settle(app);
    check("back-restores-edited-home-input", app.current_url_ == origin() + "/" && value(app) == query);
    if (!element(app, "#kw")) return;
    click(app, "#kw");
    select_all(app);
    type_utf8(app, "第二次搜索");
    app.enqueue_message(MSG_SPCHAR, 0, '\t');
    app.drain_messages();
    check("tab-focuses-submit-control", app.input_mode_ == BrowserInputMode::Page && !(last_form_ime.flags & XIME_CONTEXT_ENABLED));
    click(app, "#su");
    check("submit-button-queues-get", app.load_pending_);
    settle(app);
    check("second-search-completes", app.page_text_.find("Search results page 1") != std::string::npos &&
          value(app) == "第二次搜索");
    check("parser-allocations-released", browser_parser_live_allocations() == 0);
}

void local_script_probe(BrowserApp &app)
{
    load(app, origin() + "/js");
    const auto input = element(app, "#js-kw");
    check("javascript-created-form-and-input", input && element(app, "#js-form") &&
          element(app, "#js-su") && browser_form_visible(input));
    check("javascript-dom-content-loaded", text(app, "#js-ready") == "DOM ready");
    if (!input || !browser_form_visible(input)) return;
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MICROTASK begin\n"));
    const bool microtasks_queued = app.script_runtime_ && app.script_runtime_->evaluate(
        "(function(){const saved=globalThis.Promise,order=[],target=document.getElementById('js-ready');"
        "function PagePromise(){throw Error('page Promise constructor must not drive native microtasks');}"
        "PagePromise.resolve=function(){throw Error('page Promise.resolve must not drive native microtasks');};"
        "globalThis.Promise=PagePromise;"
        "const observer=new MutationObserver(function(){observer.disconnect();order.push('observer');});"
        "observer.observe(target,{attributes:true});"
        "queueMicrotask(function(){order.push('first');});target.setAttribute('data-microtask-trigger','yes');"
        "queueMicrotask(function(){throw Error('expected fixture microtask error');});"
        "queueMicrotask(function(){order.push('third');globalThis.Promise=saved;"
        "target.setAttribute('data-microtask-result',order.join(','));});})();",
        "<native-microtask-regression>");
    const auto microtask_started = browser_http_now_ms();
    while (microtasks_queued && text(app, "#js-ready") == "DOM ready" &&
           std::string(element(app, "#js-ready")->get_attr("data-microtask-result", "")).empty() &&
           browser_http_now_ms() - microtask_started < 1000) tick(app);
    check("javascript-native-microtasks-survive-page-promise-and-errors", microtasks_queued &&
          std::string(element(app, "#js-ready")->get_attr("data-microtask-result", "")) == "first,observer,third");
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MICROTASK end\n"));
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS GC begin\n"));
    const auto before_gc = app.script_runtime_ ? app.script_runtime_->live_nodes() : 0;
    const bool allocated = app.script_runtime_ && app.script_runtime_->evaluate(
        "(function(){for(let index=0;index<60000;++index){const node=document.createElement('div');"
        "if(index%10===0)node.addEventListener('unused-fixture-event',function(){return node.id;});}})();",
        "<native-dom-gc-regression>");
    if (app.script_runtime_) app.script_runtime_->collect_garbage();
    const auto after_gc = app.script_runtime_ ? app.script_runtime_->live_nodes() : 50000;
    char gc_message[240];
    std::snprintf(gc_message, sizeof(gc_message), "BROWSER_FORMS GC nodes before=%llu after=%llu\n",
                  static_cast<unsigned long long>(before_gc), static_cast<unsigned long long>(after_gc));
    xapi_OutputSerial(gc_message);
    check("javascript-gc-allocates-sixty-thousand-transient-nodes", allocated);
    check("javascript-gc-reclaims-detached-native-nodes", allocated && after_gc < 50000);
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS GC end\n"));
    sample_heap(app, "oom-begin", true);
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS OOM begin\n"));
    const bool oom_evaluated = app.script_runtime_->evaluate(
        "(function(){let chunks=[],caught=false,type='none';"
        "try{for(let index=0;index<4096;++index)chunks.push(new Uint8Array(32768));}"
        "catch(error){caught=true;type=error===null?'null':typeof error;}"
        "chunks=null;console.log('expected fixture OOM caught: '+caught+' type='+type);"
        "document.getElementById('js-ready').setAttribute('data-oom',caught?'caught':'not-caught');})();",
        "<native-oom-recovery-regression>");
    app.script_runtime_->collect_garbage();
    const auto oom_ready = element(app, "#js-ready");
    check("javascript-native-oom-is-caught-without-crash", oom_evaluated && oom_ready &&
          std::string(oom_ready->get_attr("data-oom", "")) == "caught");
    const bool oom_recovered = app.script_runtime_->evaluate(
        "document.getElementById('js-ready').setAttribute('data-recovered','yes');",
        "<native-oom-recovered-vm>");
    check("javascript-native-oom-vm-remains-usable", oom_recovered && oom_ready &&
          std::string(oom_ready->get_attr("data-recovered", "")) == "yes");
    sample_heap(app, "oom-end", true);
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS OOM end\n"));
    // All subsequent input, delegated click and submit listeners belong to the
    // same attached form and VM, and must survive the explicit native GC.
    click(app, "#js-cancel");
    settle(app);
    check("javascript-delegated-click-cancels-default", app.current_url_ == origin() + "/js" &&
          text(app, "#js-echo") == "cancelled:1");
    if (!click(app, "#js-kw")) return;
    type_utf8(app, query);
    check("javascript-created-control-accepts-chinese", value(app, "#js-kw") == query);
    check("javascript-input-listener-sees-native-value", text(app, "#js-echo") == "input:" + query);
    snapshot(app, "js-form");
    app.enqueue_message(MSG_SPCHAR, 0, '\n');
    app.drain_messages();
    check("javascript-submit-listener-queues-navigation", app.load_pending_);
    settle(app);
    check("javascript-submit-listener-modifies-hidden-field", !app.page_failed_ &&
          app.current_url_.find(origin() + "/js/search?") == 0 &&
          app.current_url_.find("stamp=event%3A") != std::string::npos &&
          text(app, "#js-result") == "JavaScript form submitted");
    snapshot(app, "js-results");
    if (click(app, "#js-open")) settle(app);
    check("javascript-click-location-opens-result", app.current_url_ == origin() + "/js/article" &&
          text(app, "#js-article") == "JavaScript result opened");
}

void native_math_probe(BrowserApp &app)
{
    // This must use the guest's linked shim. Host-only JS tests otherwise pick
    // up the host libm and can miss a native infinite argument-reduction loop.
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MATH begin\n"));
    load(app, origin() + "/js/math");
    check("javascript-native-math-large-and-special-values", text(app, "#math-status") == "Math native bounded");
    check("javascript-native-extended-math-and-number-abi", text(app, "#extended-math-status") == "Extended math valid");
    check("javascript-performance-clock-progresses-within-script", text(app, "#clock-status") == "Clock advanced");
    const auto idle_started = browser_http_now_ms();
    while (text(app, "#idle-status") == "waiting" && browser_http_now_ms() - idle_started < 1500) tick(app);
    check("javascript-idle-deadline-expires-within-callback", text(app, "#idle-status") == "Idle budget elapsed");
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MATH end\n"));
}

#ifdef BROWSER_FORMS_LIVE
litehtml::element::ptr live_search_input(BrowserApp &app)
{
    // Modern Baidu can retain an inert, display:none #kw while JavaScript
    // creates a different input. Only a real, visible editable control counts.
    for (const auto &control : app.forms_.controls)
    {
        if (control.editable() && !control.disabled && !control.read_only &&
            control.name == "wd" && browser_form_visible(control.element)) return control.element;
    }
    // The live page also serves a script-driven search box outside its inert
    // form. This selector only discovers what to click; product behavior still
    // depends on the page's handlers and cannot be replaced by a synthetic URL.
    const auto chat = element(app, "#chat-textarea");
    for (const auto &control : app.forms_.controls)
        if (control.element == chat && control.editable() && !control.disabled && !control.read_only &&
            browser_form_visible(control.element)) return control.element;
    return nullptr;
}

litehtml::element::ptr live_search_button(BrowserApp &app)
{
    for (const char *selector : {"#chat-submit-button", "#su"})
    {
        const auto button = element(app, selector);
        if (button && browser_form_visible(button)) return button;
    }
    return nullptr;
}

bool live_check(const char *name, bool ok)
{
    char message[240];
    std::snprintf(message, sizeof(message), "BROWSER_FORMS LIVE check-%s %s\n", ok ? "pass" : "fail", name);
    xapi_OutputSerial(message);
    return ok;
}

bool in_real_pager(litehtml::element::const_ptr node)
{
    for (; node; node = node->parent())
        if (std::strcmp(node->get_attr("id", ""), "page") == 0) return true;
    return false;
}

void pager_node_diagnostic(const litehtml::element::ptr &node, const char *relation)
{
    const auto box = node->get_placement();
    char message[480];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS PAGER relation=%s tag=%s id=%s display=%d visibility=%d box=%d,%d,%d,%d css-width=%s css-height=%s attr-width=%s\n",
                  relation, node->get_tagName(), node->get_attr("id", ""), static_cast<int>(node->css().get_display()),
                  static_cast<int>(node->css().get_visibility()), static_cast<int>(box.x), static_cast<int>(box.y),
                  static_cast<int>(box.width), static_cast<int>(box.height), node->css().get_width().to_string().c_str(),
                  node->css().get_height().to_string().c_str(), node->get_attr("width", ""));
    xapi_OutputSerial(message);
}

litehtml::element::ptr visible_pagination_control(BrowserApp &app, bool require_svg_next = false)
{
    litehtml::element::ptr next, second;
    for (const auto &anchor : app.document_->root()->select_all("a"))
    {
        std::string label;
        anchor->get_text(label);
        label = trim_copy(label);
        const bool is_next = label.find("下一页") != std::string::npos;
        const bool in_pager = in_real_pager(anchor);
        if (!is_next && !(in_pager && label == "2")) continue;
        litehtml::position box;
        const bool laid_out = visible_click_box(anchor, box);
        const std::string href = anchor->get_attr("href", "");
        char message[480];
        std::snprintf(message, sizeof(message), "BROWSER_FORMS PAGER label=%s in-page=%u laid-out=%u href=%s\n",
                      label.c_str(), in_pager, laid_out, shorten_url_for_log(href).c_str());
        xapi_OutputSerial(message);
        pager_node_diagnostic(anchor, "anchor");
        for (const auto &child : anchor->children()) pager_node_diagnostic(child, "child");
        unsigned count = 0;
        for (auto parent = anchor->parent(); parent && count < 6; parent = parent->parent(), ++count)
            pager_node_diagnostic(parent, "ancestor");
        if (!in_pager || !laid_out || href.empty() || href.find("pn=") == std::string::npos) continue;
        if (is_next && !next) next = anchor;
        if (label == "2" && !second) second = anchor;
    }
    // The site's next arrow is a zero-width inline SVG on this renderer.
    // Its existing visible page-number link is a real alternative UI control.
    return require_svg_next ? next : next ? next : second;
}

void live_memory_diagnostics(BrowserApp &app, const char *stage, bool failure = false)
{
    static bool failure_sampled = false;
    if (!app.script_runtime_ || (failure && failure_sampled)) return;
    if (failure) failure_sampled = true;
    // This scan runs between VM executions, only once after the live load and
    // once on failure. Ordinary tick samples above use cheap allocator counters.
    const auto memory = app.script_runtime_->memory_breakdown();
    const auto counters = app.script_runtime_->memory_statistics();
    char message[480];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS VMDETAIL stage=%s allocated=%llu accounted=%llu objects=%llu object-bytes=%llu strings=%llu string-bytes=%llu atoms=%llu atom-bytes=%llu\n",
                  stage, static_cast<unsigned long long>(memory.allocated), static_cast<unsigned long long>(memory.accounted),
                  static_cast<unsigned long long>(memory.objects), static_cast<unsigned long long>(memory.object_bytes),
                  static_cast<unsigned long long>(memory.strings), static_cast<unsigned long long>(memory.string_bytes),
                  static_cast<unsigned long long>(memory.atoms), static_cast<unsigned long long>(memory.atom_bytes));
    xapi_OutputSerial(message);
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS VMDETAIL properties=%llu property-bytes=%llu shapes=%llu shape-bytes=%llu functions=%llu function-bytes=%llu bytecode=%llu arrays=%llu fast-elements=%llu binary=%llu binary-bytes=%llu\n",
                  static_cast<unsigned long long>(memory.properties), static_cast<unsigned long long>(memory.property_bytes),
                  static_cast<unsigned long long>(memory.shapes), static_cast<unsigned long long>(memory.shape_bytes),
                  static_cast<unsigned long long>(memory.functions), static_cast<unsigned long long>(memory.function_bytes),
                  static_cast<unsigned long long>(memory.bytecode_bytes), static_cast<unsigned long long>(memory.arrays),
                  static_cast<unsigned long long>(memory.fast_array_elements), static_cast<unsigned long long>(memory.binary_objects),
                  static_cast<unsigned long long>(memory.binary_object_bytes));
    xapi_OutputSerial(message);
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS VMLARGE stage=%s live=%llu peak=%llu count=%llu largest-ok=%llu largest-request=%llu\n",
                  stage, static_cast<unsigned long long>(counters.large_live_bytes),
                  static_cast<unsigned long long>(counters.large_peak_bytes), static_cast<unsigned long long>(counters.large_live_count),
                  static_cast<unsigned long long>(counters.largest_successful_allocation),
                  static_cast<unsigned long long>(counters.largest_allocation_request));
    xapi_OutputSerial(message);
    for (unsigned index = 0; index < 8; ++index)
    {
        std::snprintf(message, sizeof(message), "BROWSER_FORMS VMBUCKET index=%u bytes=%llu count=%llu\n", index,
                      static_cast<unsigned long long>(counters.large_bucket_bytes[index]),
                      static_cast<unsigned long long>(counters.large_bucket_counts[index]));
        xapi_OutputSerial(message);
    }
}

void live_resource_diagnostics(BrowserApp &app)
{
    char message[2048];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS LIVE script-state executed=%u bytes=%llu pending-dynamic=%llu dom-ready=%u load-ready=%u native-live=%llu\n",
                  app.executed_scripts_, static_cast<unsigned long long>(app.script_bytes_),
                  static_cast<unsigned long long>(app.dynamic_scripts_.size()), app.script_dom_ready_, app.script_load_ready_,
                  static_cast<unsigned long long>(app.script_runtime_ ? app.script_runtime_->live_nodes() : 0));
    xapi_OutputSerial(message);
    for (const auto &script : app.deferred_scripts_)
    {
        const auto *job = app.resource_jobs_.find(script.url);
        // Synchronous and inline programs have no resource-queue job.
        if (script.applied && (!job || job->response.ok)) continue;
        std::snprintf(message, sizeof(message),
                      "BROWSER_FORMS LIVE script-resource applied=%u queued=%u finished=%u status=%d error=%lld url=%s\n",
                      script.applied, job != nullptr, job ? job->finished : false, job ? job->response.status_code : 0,
                      job ? job->response.error_code : 0, shorten_url_for_log(script.url).c_str());
        xapi_OutputSerial(message);
    }
    for (const auto &node : app.dynamic_scripts_)
    {
        std::snprintf(message, sizeof(message), "BROWSER_FORMS LIVE pending-script url=%s\n",
                      shorten_url_for_log(node->get_attr("src", "")).c_str());
        xapi_OutputSerial(message);
    }
    for (const auto &entry : app.resource_cache_)
    {
        if (entry.result.ok && entry.result.status_code < 400) continue;
        std::snprintf(message, sizeof(message), "BROWSER_FORMS LIVE failed-resource status=%d error=%lld url=%s detail=%s\n",
                      entry.result.status_code, entry.result.error_code, shorten_url_for_log(entry.url).c_str(),
                      entry.result.error.c_str());
        xapi_OutputSerial(message);
    }
}

bool xingji_check(const char *name, bool ok)
{
    char message[240];
    std::snprintf(message, sizeof(message), "BROWSER_FORMS XINGJI check-%s %s\n", ok ? "pass" : "fail", name);
    xapi_OutputSerial(message);
    return ok;
}

#ifdef BROWSER_FORMS_LIVE_CSS
bool css_check(const char *name, bool ok)
{
    char message[240];
    std::snprintf(message, sizeof(message), "BROWSER_FORMS CSS check-%s %s\n", ok ? "pass" : "fail", name);
    xapi_OutputSerial(message);
    return ok;
}

bool near_value(float actual, float expected, float tolerance = 1)
{
    return actual >= expected - tolerance && actual <= expected + tolerance;
}

int css_hundredths(float value)
{
    return static_cast<int>(value * 100 + (value < 0 ? -.5f : .5f));
}

litehtml::position native_border_box(const litehtml::element::ptr &node)
{
    if (!node) return {};
    const auto render = node->get_render_item();
    litehtml::position::vector boxes;
    if (render) render->get_rendering_boxes(boxes);
    if (boxes.empty()) return node->get_placement();
    auto result = boxes.front();
    for (const auto &box : boxes)
    {
        const float right = std::max(result.right(), box.right()), bottom = std::max(result.bottom(), box.bottom());
        result.x = std::min(result.x, box.x);
        result.y = std::min(result.y, box.y);
        result.width = right - result.x;
        result.height = bottom - result.y;
    }
    return result;
}

void css_geometry_log(BrowserApp &app, const char *selector)
{
    const auto node = element(app, selector);
    if (!node) return;
    const auto box = native_border_box(node), content = node->get_placement();
    const auto &pad = node->css().get_padding();
    char message[640];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS CSS geometry selector=%s units=1/100px border100=%d,%d,%d,%d content100=%d,%d,%d,%d padding100=%d,%d,%d,%d font100=%d min-height100=%d\n",
                  selector, css_hundredths(box.x), css_hundredths(box.y), css_hundredths(box.width), css_hundredths(box.height),
                  css_hundredths(content.x), css_hundredths(content.y), css_hundredths(content.width), css_hundredths(content.height),
                  css_hundredths(pad.top.calc_percent(app.content_width())), css_hundredths(pad.right.calc_percent(app.content_width())),
                  css_hundredths(pad.bottom.calc_percent(app.content_width())), css_hundredths(pad.left.calc_percent(app.content_width())),
                  css_hundredths(node->css().get_font_size()),
                  css_hundredths(node->css().get_min_height().calc_percent(app.content_height())));
    xapi_OutputSerial(message);
}

XCOLORA native_page_pixel(BrowserApp &app, int x, int y)
{
    XCOLORA pixel {};
    xapi_ReadBufferA(app.window_, app.content_x() + x, app.content_y() + y - app.scroll_y_, 1, 1, &pixel);
    return pixel;
}

bool pixel_near(const XCOLORA &pixel, int red, int green, int blue, int tolerance = 15)
{
    return near_value(pixel.Red, red, tolerance) && near_value(pixel.Green, green, tolerance) &&
        near_value(pixel.Blue, blue, tolerance);
}

XCOLORA fixture_pixel(BrowserApp &app, const char *selector, float x, float y)
{
    const auto node = element(app, selector);
    if (!node) return {};
    const auto box = node->get_placement();
    const int document_x = static_cast<int>(box.x + box.width * x), document_y = static_cast<int>(box.y + box.height * y);
    const auto pixel = native_page_pixel(app, document_x, document_y);
    char message[240];
    std::snprintf(message, sizeof(message), "BROWSER_FORMS CSS pixel selector=%s doc-at=%d,%d rgba=%u,%u,%u,%u\n",
                  selector, document_x, document_y, pixel.Red, pixel.Green, pixel.Blue, pixel.Alpha);
    xapi_OutputSerial(message);
    return pixel;
}

void local_css_paint_probe(BrowserApp &app)
{
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS CSS PAINT begin\n"));
    load(app, origin() + "/css-paint");
    const bool dom = element(app, "#paint-linear") && element(app, "#paint-alpha") &&
        element(app, "#paint-radial") && element(app, "#paint-conic");
    check("css-gradient-fixture-dom", dom);
    if (!dom)
    {
        xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS CSS PAINT end\n"));
        return;
    }
    const bool linear = pixel_near(fixture_pixel(app, "#paint-linear", .25f, .5f), 191, 0, 64) &&
        pixel_near(fixture_pixel(app, "#paint-linear", .75f, .5f), 64, 0, 191);
    const bool alpha = pixel_near(fixture_pixel(app, "#paint-alpha", .25f, .5f), 64, 0, 191) &&
        pixel_near(fixture_pixel(app, "#paint-alpha", .75f, .5f), 191, 0, 64);
    const bool radial = pixel_near(fixture_pixel(app, "#paint-radial", .5f, .5f), 255, 0, 0, 20) &&
        pixel_near(fixture_pixel(app, "#paint-radial", .05f, .05f), 26, 0, 229, 25);
    const bool conic = pixel_near(fixture_pixel(app, "#paint-conic", .5f, .07f), 255, 0, 0, 20) &&
        pixel_near(fixture_pixel(app, "#paint-conic", .5f, .93f), 0, 0, 255, 20);
    const bool diagonal = pixel_near(fixture_pixel(app, "#paint-diagonal", .1f, .9f), 229, 0, 26, 20) &&
        pixel_near(fixture_pixel(app, "#paint-diagonal", .9f, .1f), 26, 0, 229, 20);
    const bool ellipse = pixel_near(fixture_pixel(app, "#paint-ellipse", .5f, .5f), 255, 0, 0, 20) &&
        pixel_near(fixture_pixel(app, "#paint-ellipse", .5f, .25f), 64, 0, 191, 20) &&
        pixel_near(fixture_pixel(app, "#paint-ellipse", .8125f, .5f), 64, 0, 191, 20);
    // The existing angle representation is float: the finite 1e30f value
    // normalizes to 120 degrees. Exercise the actual preprocessing TU math,
    // then compare independently painted pixels with the ordinary CSS angle.
    const auto large_a = fixture_pixel(app, "#paint-large", .1f, .1f);
    const auto large_b = fixture_pixel(app, "#paint-large", .9f, .9f);
    const auto reference_a = fixture_pixel(app, "#paint-reference", .1f, .1f);
    const auto reference_b = fixture_pixel(app, "#paint-reference", .9f, .9f);
    const bool large = pixel_near(large_a, reference_a.Red, reference_a.Green, reference_a.Blue, 5) &&
        pixel_near(large_b, reference_b.Red, reference_b.Green, reference_b.Blue, 5) &&
        large_a.Red > large_b.Red + 80 && large_b.Blue > large_a.Blue + 80;
    const bool repeat_zero = pixel_near(fixture_pixel(app, "#paint-repeat-zero", .25f, .5f), 191, 128, 191, 5) &&
        pixel_near(fixture_pixel(app, "#paint-repeat-zero", .75f, .5f), 191, 128, 191, 5);
    const bool repeat_tiny = pixel_near(fixture_pixel(app, "#paint-repeat-tiny", .25f, .5f), 191, 128, 191, 5) &&
        pixel_near(fixture_pixel(app, "#paint-repeat-tiny", .75f, .5f), 191, 128, 191, 5);
    const auto negative_a = fixture_pixel(app, "#paint-repeat-negative", .0125f, .5f);
    const auto negative_b = fixture_pixel(app, "#paint-repeat-negative", .0375f, .5f);
    const auto negative_a_again = fixture_pixel(app, "#paint-repeat-negative", .0625f, .5f);
    const auto negative_b_again = fixture_pixel(app, "#paint-repeat-negative", .0875f, .5f);
    const bool repeat_negative = pixel_near(negative_a, negative_a_again.Red, negative_a_again.Green, negative_a_again.Blue, 5) &&
        pixel_near(negative_b, negative_b_again.Red, negative_b_again.Green, negative_b_again.Blue, 5) &&
        negative_a.Red > negative_b.Red + 80 && negative_b.Blue > negative_a.Blue + 80;
    check("css-linear-gradient-native-pixels", linear);
    check("css-alpha-gradient-native-source-over", alpha);
    check("css-radial-gradient-native-pixels", radial);
    check("css-conic-gradient-native-pixels", conic);
    check("css-diagonal-gradient-native-pixels", diagonal);
    check("css-elliptical-gradient-native-pixels", ellipse);
    check("css-large-finite-angle-native-pixels", large);
    check("css-zero-period-gradient-native-average", repeat_zero);
    check("css-subpixel-period-gradient-native-average", repeat_tiny);
    check("css-negative-stop-gradient-native-repeat", repeat_negative);
    snapshot(app, "css-gradient-fixture");
    if (linear && alpha && radial && conic && diagonal && ellipse && large && repeat_zero && repeat_tiny && repeat_negative)
        xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS CSS fixture-complete\n"));
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS CSS PAINT end\n"));
}

void xingji_css_probe(BrowserApp &app)
{
    for (const char *selector : {".home-hero", ".home-hero__content", "#home-title", ".home-hero .home-actions",
             ".home-hero .home-button--primary", ".home-hero__bottom", ".home-hero__explore", ".home-hero__caption",
             ".site-footer", ".site-footer__content", ".site-footer__brand", ".site-footer__bottom"})
        css_geometry_log(app, selector);
    const auto hero = element(app, ".home-hero"), content = element(app, ".home-hero__content");
    const auto title = element(app, "#home-title"), explore = element(app, ".home-hero__explore");
    const auto caption = element(app, ".home-hero__caption"), footer = element(app, ".site-footer");
    const auto footer_content = element(app, ".site-footer__content"), brand = element(app, ".site-footer__brand");
    const float inline_padding = std::clamp(app.content_width() * .06f, 24.f, 112.f);
    bool lengths = false, spacing = false, separated = false, footer_spacing = false;
    if (hero && title)
        lengths = near_value(hero->css().get_min_height().calc_percent(app.content_height()), app.content_height() - 64) &&
            native_border_box(hero).height >= app.content_height() - 65 &&
            near_value(title->css().get_font_size(), std::clamp(app.content_width() * .041f, 40.f, 66.f));
    if (content && title)
    {
        const auto &pad = content->css().get_padding();
        spacing = near_value(pad.left.calc_percent(app.content_width()), inline_padding) &&
            near_value(pad.right.calc_percent(app.content_width()), inline_padding) &&
            near_value(pad.top.calc_percent(app.content_width()), 96) && near_value(pad.bottom.calc_percent(app.content_width()), 136) &&
            title->get_placement().x >= inline_padding - 2;
    }
    if (explore && caption && browser_form_visible(explore) && browser_form_visible(caption))
    {
        const auto explore_box = native_border_box(explore), caption_box = native_border_box(caption);
        const auto buttons = app.document_->root()->select_all(".home-hero .home-button");
        separated = buttons.size() >= 2 && !explore_box.does_intersect(&caption_box);
        for (const auto &button : buttons)
        {
            const auto box = native_border_box(button);
            separated = separated && browser_form_visible(button) && box.width > 0 && box.height > 0 &&
                !box.does_intersect(&explore_box) && !box.does_intersect(&caption_box);
        }
    }
    if (footer && footer_content && brand)
    {
        const auto &pad = footer_content->css().get_padding();
        footer_spacing = near_value(pad.left.calc_percent(app.content_width()), inline_padding) &&
            near_value(pad.right.calc_percent(app.content_width()), inline_padding) &&
            near_value(pad.top.calc_percent(app.content_width()), 56) && near_value(pad.bottom.calc_percent(app.content_width()), 28) &&
            native_border_box(brand).x >= inline_padding - 2 &&
            native_border_box(brand).y - native_border_box(footer).y >= 54;
    }
    css_check("real-hero-calc-and-title-clamp", lengths);
    css_check("real-hero-logical-padding", spacing);
    css_check("real-cta-explore-caption-do-not-overlap", separated);
    css_check("real-footer-logical-padding", footer_spacing);
    if (lengths && spacing && separated && footer_spacing)
        xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS CSS geometry-complete\n"));
    app.scroll_y_ = 0;
    app.invalidate_content();
    app.render();
    std::set<unsigned> colors;
    int minimum = 255, maximum = 0;
    if (hero)
    {
        const auto box = native_border_box(hero);
        const int top = std::max(90, static_cast<int>(box.y + 50));
        const int bottom = std::min(app.content_height() - 70, static_cast<int>(box.y + box.height * .65f));
        for (int row = 0; row < 5 && bottom > top; ++row)
            for (int column = 0; column < 5; ++column)
            {
                const int x = app.content_width() * (76 + column * 4) / 100;
                const int y = top + (bottom - top) * row / 4;
                const auto pixel = native_page_pixel(app, x, y);
                colors.insert((unsigned(pixel.Red / 8) << 10) | (unsigned(pixel.Green / 8) << 5) | unsigned(pixel.Blue / 8));
                minimum = std::min(minimum, int(std::min({pixel.Red, pixel.Green, pixel.Blue})));
                maximum = std::max(maximum, int(std::max({pixel.Red, pixel.Green, pixel.Blue})));
            }
    }
    char pixels[240];
    std::snprintf(pixels, sizeof(pixels), "BROWSER_FORMS CSS hero-pixels colors=%u min=%d max=%d\n",
                  static_cast<unsigned>(colors.size()), minimum, maximum);
    xapi_OutputSerial(pixels);
    if (css_check("real-hero-background-is-not-solid-first-stop", colors.size() >= 4 && maximum - minimum >= 30))
        xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS CSS hero-pixels-complete\n"));
    snapshot(app, "xingji-css-hero");
    if (hero)
    {
        app.scroll_y_ = std::max(0, static_cast<int>(native_border_box(hero).bottom()) - app.content_height() + 30);
        app.clamp_scroll();
        app.invalidate_content();
        snapshot(app, "xingji-css-cta");
    }
    if (footer)
    {
        app.scroll_y_ = std::max(0, static_cast<int>(native_border_box(footer).y) - 90);
        app.clamp_scroll();
        app.invalidate_content();
        snapshot(app, "xingji-css-footer");
    }
}
#endif

bool xingji_body_text(BrowserApp &app, const char *selector, const char *expected, const char *screenshot)
{
    const auto node = element(app, selector);
    std::string content;
    if (node) node->get_text(content);
    std::vector<litehtml::element::ptr> text_nodes;
    std::vector<litehtml::element::ptr> pending;
    if (node) pending.push_back(node);
    while (!pending.empty())
    {
        const auto current = pending.back();
        pending.pop_back();
        if (current->is_text())
        {
            std::string text;
            current->get_text(text);
            if (!trim_copy(text).empty()) text_nodes.push_back(current);
        }
        // Keep document order so the first actual text, rather than an
        // arbitrary last descendant, establishes where the reader starts.
        pending.insert(pending.end(), current->children().rbegin(), current->children().rend());
    }
    const auto box = node ? node->get_placement() : litehtml::position();
    const auto first_box = !text_nodes.empty() ? text_nodes.front()->get_placement() : litehtml::position();
    bool horizontal = !text_nodes.empty();
    for (const auto &text : text_nodes)
    {
        const auto text_box = text->get_placement();
        // el_text draws using its parent's font. Its own css.font_size stays
        // at the default zero even when the real glyphs are laid out normally.
        const auto parent = text->parent();
        const bool bounded = browser_form_visible(text) && parent && parent->css().get_font_size() >= 8 &&
            text_box.x >= 0 && text_box.right() <= app.content_width();
        if (!bounded)
        {
            char diagnostic[320];
            std::snprintf(diagnostic, sizeof(diagnostic),
                          "BROWSER_FORMS XINGJI rejected-text selector=%s box=%d,%d,%d,%d parent-font=%d visible=%u\n",
                          selector, static_cast<int>(text_box.x), static_cast<int>(text_box.y),
                          static_cast<int>(text_box.width), static_cast<int>(text_box.height),
                          parent ? static_cast<int>(parent->css().get_font_size()) : 0, browser_form_visible(text));
            xapi_OutputSerial(diagnostic);
        }
        horizontal = horizontal && bounded;
    }
    if (!text_nodes.empty())
    {
        app.scroll_y_ = std::max(0, static_cast<int>(first_box.y) - app.content_height() / 3);
        app.clamp_scroll();
        app.invalidate_content();
        app.render();
    }
    const auto chrome = app.chrome_layout();
    const int obscured_top = app.notice_visible() ? std::max(0, chrome.banner.bottom() - app.content_y()) : 0;
    const bool vertical = !text_nodes.empty() && first_box.y - app.scroll_y_ >= obscured_top &&
        first_box.bottom() - app.scroll_y_ <= app.content_height();
    char message[640];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS XINGJI body selector=%s present=%u text-match=%u text-nodes=%u horizontal=%u vertical=%u box=%d,%d,%d,%d first-text=%d,%d,%d,%d parent-font=%d scroll=%d viewport=%d,%d text=%s\n",
                  selector, bool(node), content.find(expected) != std::string::npos,
                  static_cast<unsigned>(text_nodes.size()), horizontal, vertical,
                  static_cast<int>(box.x), static_cast<int>(box.y), static_cast<int>(box.width),
                  static_cast<int>(box.height), static_cast<int>(first_box.x), static_cast<int>(first_box.y),
                  static_cast<int>(first_box.width), static_cast<int>(first_box.height),
                  !text_nodes.empty() && text_nodes.front()->parent() ?
                      static_cast<int>(text_nodes.front()->parent()->css().get_font_size()) : 0, app.scroll_y_,
                  app.content_width(), app.content_height(), content.substr(0, 180).c_str());
    xapi_OutputSerial(message);
    const bool ok = node && browser_form_visible(node) && horizontal && vertical &&
        content.find(expected) != std::string::npos && box.width >= 40 && box.height >= 12;
    xingji_check(selector, ok);
    if (screenshot) snapshot(app, screenshot);
    return ok;
}

void xingji_body_probe(BrowserApp &app)
{
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS XINGJI begin\n"));
    load(app, "https://www.xingjisoft.com/", false);
    const bool loaded = app.document_ && !app.page_failed_ &&
        app.current_url_.find("https://www.xingjisoft.com/") == 0;
    xingji_check("real-home-loaded", loaded);
    snapshot(app, "xingji-home-top");
    if (!loaded) return;
    live_resource_diagnostics(app);
#ifdef BROWSER_FORMS_LIVE_CSS
    xingji_css_probe(app);
#endif
    // SSR headings and prose must have native text layout. A loaded URL, a
    // logo or a DOM string by itself cannot establish that the body is drawn.
    const bool title = xingji_body_text(app, "#home-title", "XJ380 现在开源", "xingji-hero-title");
    const bool description = xingji_body_text(app, ".home-hero__description", "XJ380 正式开源", nullptr);
    const bool products = xingji_body_text(app, "#products-title", "我们的作品及服务", "xingji-products");
    const bool studio = xingji_body_text(app, "#studio-title", "为兴趣而聚，为爱发电", "xingji-studio");
    if (title && description && products && studio)
        xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS XINGJI complete\n"));
}

#ifdef BROWSER_FORMS_LIVE_GRID
void xingji_asset_diagnostics(BrowserApp &app, const char *phase);
#endif

#ifdef BROWSER_FORMS_LIVE_MODULES
bool modules_check(const char *name, bool okay)
{
    char message[320];
    std::snprintf(message, sizeof(message), "BROWSER_FORMS MODULES check-%s %s\n", okay ? "pass" : "fail", name);
    xapi_OutputSerial(message);
    return okay;
}

// These expressions only inspect the site's own framework and focus state.
// All events and navigation below come from the native window-message path.
bool modules_vue_readonly(BrowserApp &app, const char *route, bool focused_menu = false)
{
    if (!app.script_runtime_) return false;
    std::string assertion =
        "(()=>{const app=document.getElementById('app');const vue=app&&app.__vue_app__;"
        "const router=vue&&vue.config.globalProperties.$router;"
        "if(!router||router.currentRoute.value.path!=='" + std::string(route) +
        "')throw new Error('native read-only probe: original Vue router is not ready');";
    if (focused_menu)
        assertion += "if(document.activeElement!==document.querySelector('.site-nav__toggle'))"
                     "throw new Error('native read-only probe: menu focus was not restored');";
    assertion += "})()";
    return app.script_runtime_->evaluate(assertion, "<native-read-only-module-observation>");
}

std::map<std::string, std::string> modules_site_links(BrowserApp &app)
{
    std::map<std::string, std::string> result;
    std::vector<litehtml::element::ptr> pending;
    if (app.document_ && app.document_->root()) pending.push_back(app.document_->root());
    while (!pending.empty())
    {
        const auto current = pending.back();
        pending.pop_back();
        if (current->get_tagName() && std::strcmp(current->get_tagName(), "link") == 0)
        {
            const std::string rel = lower_copy(current->get_attr("rel", ""));
            const auto url = app.resolve_url(current->get_attr("href", ""), app.base_url_);
            if (browser_same_origin(app.current_url_, url) &&
                (rel == "stylesheet" || rel == "modulepreload")) result[url] = rel;
        }
        pending.insert(pending.end(), current->children().begin(), current->children().end());
    }
    return result;
}

void modules_identity(BrowserApp &app, const char *phase, const litehtml::document::ptr &original_document,
                      const BrowserScriptRuntime *original_runtime, unsigned original_serial)
{
    char message[640];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS MODULES identity phase=%s same-document=%u same-runtime=%u serial=%u original-serial=%u history-index=%d history-size=%u url=%s\n",
                  phase, original_document == app.document_, original_runtime == app.script_runtime_.get(),
                  app.document_serial_, original_serial, app.history_index_, static_cast<unsigned>(app.history_.size()),
                  shorten_url_for_log(app.current_url_).c_str());
    xapi_OutputSerial(message);
}

void modules_menu_observation(BrowserApp &app, const char *phase)
{
    const auto button = element(app, ".site-nav__toggle"), menu = element(app, "#site-mobile-menu");
    const auto button_box = button ? native_border_box(button) : litehtml::position();
    const auto menu_box = menu ? native_border_box(menu) : litehtml::position();
    char message[640];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS MODULES menu phase=%s expanded=%s button-visible=%u button100=%d,%d,%d,%d menu-visible=%u menu100=%d,%d,%d,%d style=%s\n",
                  phase, button ? button->get_attr("aria-expanded", "missing") : "missing", button && browser_form_visible(button),
                  css_hundredths(button_box.x), css_hundredths(button_box.y), css_hundredths(button_box.width),
                  css_hundredths(button_box.height), menu && browser_form_visible(menu), css_hundredths(menu_box.x),
                  css_hundredths(menu_box.y), css_hundredths(menu_box.width), css_hundredths(menu_box.height),
                  menu ? menu->get_attr("style", "") : "missing");
    xapi_OutputSerial(message);
}

bool modules_new_route_resources(BrowserApp &app, const std::map<std::string, std::string> &before)
{
    xingji_asset_diagnostics(app, "route");
    unsigned scripts = 0, styles = 0;
    bool okay = true;
    for (const auto &link : modules_site_links(app))
    {
        if (before.count(link.first)) continue;
        const auto *response = app.find_cached_resource(link.first);
        const bool fetched = response && response->ok && response->status_code >= 200 && response->status_code < 300;
        const auto mime = response ? lower_copy(trim_copy(response->content_type.substr(0,
            response->content_type.find(';')))) : std::string();
        const bool valid = fetched && (link.second == "stylesheet" ? mime == "text/css" : browser_module_mime(mime));
        okay = okay && valid;
        if (valid && link.second == "stylesheet") ++styles;
        if (valid && link.second == "modulepreload") ++scripts;
        char message[640];
        std::snprintf(message, sizeof(message),
                      "BROWSER_FORMS MODULES route-resource rel=%s fetched=%u valid-mime=%u status=%d bytes=%u url=%s\n",
                      link.second.c_str(), fetched, valid, response ? response->status_code : 0,
                      response ? static_cast<unsigned>(response->body.size()) : 0,
                      shorten_url_for_log(link.first).c_str());
        xapi_OutputSerial(message);
    }
    return modules_check("original-dynamic-route-modules-and-stylesheets", okay && scripts > 0 && styles > 0);
}

bool xingji_modules_probe(BrowserApp &app)
{
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MODULES begin\n"));
    const bool settled = modules_wait(app, "original-entry", [&] {
        return app.script_runtime_ && app.script_dom_ready_ && !app.load_pending_ && !app.resources_pending();
    });
    // Vue's original async bootstrap awaits the router before hydrating. Give
    // the real queued jobs turns after resource completion, without injecting
    // a bootstrap or dispatching any page event from JavaScript.
    for (unsigned i = 0; settled && i < 16; ++i) tick(app);
    const bool hydrated = modules_check("original-vue-app-and-router-hydrated", settled && modules_vue_readonly(app, "/"));
    if (!hydrated) return false;
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MODULES hydrated\n"));

    const auto original_document = app.document_;
    const auto *original_runtime = app.script_runtime_.get();
    const auto original_serial = app.document_serial_;
    const std::string home_url = app.current_url_;
    const auto before_links = modules_site_links(app);
    const auto same_document = [&] {
        return original_document == app.document_ && original_runtime == app.script_runtime_.get() &&
            original_serial == app.document_serial_;
    };
    modules_identity(app, "home", original_document, original_runtime, original_serial);
    // The deliberately unsupported third-party analytics module can leave a
    // native notice over the fixed site navigation. Preserve its diagnostics,
    // then use the notice's real close button as a user would before the menu.
    if (app.notice_visible())
    {
        live_resource_diagnostics(app);
        const auto close = app.chrome_layout().banner_close;
        app.enqueue_message(MSG_MOVE, close.x + close.w / 2, close.y + close.h / 2);
        app.enqueue_message(MSG_LBUTTON, close.x + close.w / 2, close.y + close.h / 2);
        app.drain_messages();
        if (!modules_check("native-resource-notice-close-unobscures-site-navigation", !app.notice_visible())) return false;
    }
    app.scroll_y_ = 0;
    app.invalidate_content();
    app.render();
    auto button = element(app, ".site-nav__toggle");
    auto menu = element(app, "#site-mobile-menu");
    const bool closed = modules_check("original-menu-initially-closed", button && menu &&
        std::strcmp(button->get_attr("aria-expanded", ""), "false") == 0 && !browser_form_visible(menu));
    modules_menu_observation(app, "closed");
    snapshot(app, "xingji-modules-menu-closed");
    if (!closed || !click_element(app, button)) return false;
    const bool opened = modules_wait(app, "menu-open", [&] {
        return std::strcmp(button->get_attr("aria-expanded", ""), "true") == 0 && browser_form_visible(menu) &&
            native_border_box(menu).width > 0 && native_border_box(menu).height > 0;
    });
    modules_check("native-menu-click-changes-reactive-state-and-visible-layout", opened && same_document());
    modules_menu_observation(app, "open");
    snapshot(app, "xingji-modules-menu-open");
    if (!opened) return false;

    // 128 is the actual window-system Escape special-character code. The
    // product translates it to DOM key=Escape/keyCode=27 before site listeners.
    app.enqueue_message(MSG_SPCHAR, 0, 128);
    app.drain_messages();
    const bool escaped = modules_wait(app, "menu-escape", [&] {
        return std::strcmp(button->get_attr("aria-expanded", ""), "false") == 0 && !browser_form_visible(menu);
    });
    const bool focus = escaped && modules_vue_readonly(app, "/", true);
    modules_check("native-escape-closes-menu-and-restores-site-focus", escaped && focus && same_document());
    modules_menu_observation(app, "escape");
    snapshot(app, "xingji-modules-menu-escape");
    if (!escaped || !focus || !click_element(app, button)) return false;
    const bool reopened = modules_wait(app, "menu-reopen", [&] {
        return std::strcmp(button->get_attr("aria-expanded", ""), "true") == 0 && browser_form_visible(menu);
    });
    if (!modules_check("native-menu-reopens", reopened)) return false;
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MODULES menu-complete\n"));

    // Select the page's own visible router-link. Native default full-page
    // navigation is insufficient: the held shared_ptr prevents address reuse
    // from disguising a replacement document as a successful SPA transition.
    const auto about = element(app, "#site-mobile-menu a[href='/about']");
    const std::string route_url = about ? app.resolve_url(about->get_attr("href", ""), home_url) : std::string();
    if (!modules_check("original-visible-about-router-link", about && browser_form_visible(about)) ||
        !click_element(app, about, "xingji-modules-original-route-control")) return false;
    const bool route = modules_wait(app, "original-about-route", [&] {
        return app.current_url_ == route_url && text(app, "#page-title").find("关于我们") != std::string::npos &&
            text(app, "#history-title").find("辉煌之路") != std::string::npos && !app.load_pending_;
    }, 120000);
    settle(app, false);
    modules_identity(app, "about", original_document, original_runtime, original_serial);
    const bool route_identity = modules_check("native-router-click-preserves-document-runtime-and-serial", route && same_document());
    const bool route_state = modules_check("original-vue-router-state-and-home-replacement", route &&
        modules_vue_readonly(app, "/about") && !element(app, "#home-title"));
    const bool route_resources = modules_new_route_resources(app, before_links);
    const bool route_title = xingji_body_text(app, "#page-title", "关于我们", "xingji-modules-about-title");
    const bool route_body = xingji_body_text(app, "#studio-history .site-copy", "在 2017 年的一个冬天",
                                              "xingji-modules-about-body");
    modules_check("original-route-title-and-prose-have-visible-native-layout", route_title && route_body);
    const bool route_ok = route_identity && route_state && route_resources && route_title && route_body;
    if (route_ok) xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MODULES route-complete\n"));
    if (!route) return false;

    const auto back = app.chrome_layout().back;
    const bool back_enabled = modules_check("native-toolbar-back-enabled", app.command_enabled(BrowserCommand::Back));
    if (!back_enabled) return false;
    app.enqueue_message(MSG_MOVE, back.x + back.w / 2, back.y + back.h / 2);
    app.enqueue_message(MSG_LBUTTON, back.x + back.w / 2, back.y + back.h / 2);
    app.drain_messages();
    const bool restored = modules_wait(app, "native-same-document-back", [&] {
        return app.current_url_ == home_url && text(app, "#home-title").find("XJ380 现在开源") != std::string::npos &&
            !element(app, "#history-title") && !app.load_pending_;
    }, 30000);
    settle(app, false);
    modules_identity(app, "back", original_document, original_runtime, original_serial);
    const bool back_identity = modules_check("native-back-restores-original-vue-home-in-same-document", restored &&
        same_document() && modules_vue_readonly(app, "/"));
    const bool home_body = xingji_body_text(app, "#home-title", "XJ380 现在开源", "xingji-modules-back-home");
    if (back_identity && home_body) xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MODULES back-complete\n"));
    const bool complete = closed && opened && escaped && focus && reopened && route_ok && back_identity && home_body;
    if (complete) xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS MODULES complete\n"));
    return complete;
}
#endif

#ifdef BROWSER_FORMS_LIVE_GRID
void xingji_asset_diagnostics(BrowserApp &app, const char *phase)
{
    std::set<std::string> urls;
    for (const auto &entry : app.resource_cache_)
    {
        const auto mime = lower_copy(entry.result.content_type);
        if (browser_same_origin(app.current_url_, entry.url) &&
            (mime.find("javascript") != std::string::npos || mime.find("ecmascript") != std::string::npos ||
             mime.find("text/css") != std::string::npos)) urls.insert(entry.url);
    }
    if (app.document_ && app.document_->root())
        for (const auto &node : app.document_->root()->select_all("script,link"))
        {
            const auto url = app.resolve_url(node->get_attr("src", node->get_attr("href", "")), app.base_url_);
            if (browser_same_origin(app.current_url_, url)) urls.insert(url);
        }
    unsigned index = 0;
    for (const auto &url : urls)
    {
        const auto *response = app.resource_response(url);
        if (!response) continue;
        unsigned char digest[32] {};
        char hexadecimal[65] {};
        const bool hashed = mbedtls_sha256(reinterpret_cast<const unsigned char *>(response->body.data()),
                                           response->body.size(), digest, 0) == 0;
        for (unsigned i = 0; hashed && i < 32; ++i) std::snprintf(hexadecimal + i * 2, 3, "%02x", digest[i]);
        char message[400];
        std::snprintf(message, sizeof(message),
                      "BROWSER_FORMS DIAG asset phase=%s index=%u status=%d mime=%.80s bytes=%llu sha256=%s",
                      phase, index, response->status_code, response->content_type.c_str(),
                      static_cast<unsigned long long>(response->body.size()), hashed ? hexadecimal : "unavailable");
        log_line(message);
        log_line("BROWSER_FORMS DIAG asset-url phase=" + std::string(phase) + " index=" +
                     std::to_string(index++) + " url=" + url);
    }
}

void diagnostic_length(BrowserApp &app, unsigned depth, const char *name, const litehtml::css_length &length,
                       float percentage_base)
{
    char message[480];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS DIAG length depth=%u name=%s predefined=%u predef=%d value100=%d units=%d expression=%u percentage=%u base100=%d resolved100=%d syntax=%.90s",
                  depth, name, length.is_predefined(), length.predef(), css_hundredths(length.val()),
                  static_cast<int>(length.units()), length.is_expression(), length.has_percentage(),
                  css_hundredths(percentage_base), css_hundredths(length.calc_percent(percentage_base)),
                  length.to_string().c_str());
    log_line(message);
}

void diagnostic_tracks(BrowserApp &app, unsigned depth, const litehtml::grid_track_list &columns)
{
    const bool single_fr = columns.tracks.size() == 1 &&
        columns.tracks.front().max.kind == litehtml::grid_breadth_flex &&
        near_value(columns.tracks.front().max.factor, 1, .001f);
    char message[400];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS DIAG columns depth=%u count=%u auto-repeat=%d single-1fr=%u",
                  depth, static_cast<unsigned>(columns.tracks.size()), static_cast<int>(columns.auto_repeat), single_fr);
    log_line(message);
    for (unsigned i = 0; i < columns.tracks.size() && i < 16; ++i)
    {
        const auto &track = columns.tracks[i];
        std::snprintf(message, sizeof(message),
                      "BROWSER_FORMS DIAG column depth=%u index=%u min-kind=%d max-kind=%d min-value100=%d min-units=%d max-value100=%d max-units=%d fr100=%d",
                      depth, i, static_cast<int>(track.min.kind), static_cast<int>(track.max.kind),
                      css_hundredths(track.min.value.val()), static_cast<int>(track.min.value.units()),
                      css_hundredths(track.max.value.val()), static_cast<int>(track.max.value.units()),
                      css_hundredths(track.max.factor));
        log_line(message);
    }
}

void diagnostic_intro_text(BrowserApp &app, const char *phase, const char *selector)
{
    const auto root = element(app, selector);
    if (!root) return;
    std::string full; root->get_text(full);
    unsigned dom_text = 0, leaves = 0;
    float maximum_line = 0;
    std::vector<litehtml::element::ptr> nodes {root};
    while (!nodes.empty())
    {
        const auto node = nodes.back(); nodes.pop_back();
        if (node->is_text()) ++dom_text;
        nodes.insert(nodes.end(), node->children().begin(), node->children().end());
    }
    std::vector<std::shared_ptr<litehtml::render_item>> renderers;
    if (root->get_render_item()) renderers.push_back(root->get_render_item());
    while (!renderers.empty())
    {
        const auto render = renderers.back(); renderers.pop_back();
        if (render->src_el()->is_text() && render->children().empty())
        {
            ++leaves;
            maximum_line = std::max(maximum_line, render->pos().width);
        }
        renderers.insert(renderers.end(), render->children().begin(), render->children().end());
    }
    const auto box = root->get_placement();
    const auto &css = root->css();
    char message[480];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS DIAG intro phase=%s selector=%s class=%.70s display=%d white-space=%d width100=%d height100=%d font100=%d ch100=%d dom-text=%u render-text=%u maxline100=%d native-full100=%d bytes=%u",
                  phase, selector, root->get_attr("class", ""), static_cast<int>(css.get_display()),
                  static_cast<int>(css.get_white_space()), css_hundredths(box.width), css_hundredths(box.height),
                  css_hundredths(css.get_font_size()), css_hundredths(css.get_font_metrics().ch_width), dom_text, leaves,
                  css_hundredths(maximum_line), css_hundredths(app.container_.text_width(full.c_str(), css.get_font())),
                  static_cast<unsigned>(full.size()));
    log_line(message);
}

void xingji_readonly_diagnostics(BrowserApp &app, const char *phase)
{
    unsigned long long actual_width = 0, actual_height = 0;
    xapi_GetWindowSize(app.window_, &actual_width, &actual_height);
    litehtml::media_features media;
    app.container_.get_media_features(media);
    char message[480];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS DIAG viewport phase=%s native=%llu,%llu app=%d,%d content=%d,%d media=%d,%d device=%d,%d scroll=%d",
                  phase, actual_width, actual_height, app.window_width_, app.window_height_, app.content_width(),
                  app.content_height(), static_cast<int>(media.width), static_cast<int>(media.height),
                  static_cast<int>(media.device_width), static_cast<int>(media.device_height), app.scroll_y_);
    log_line(message);
    xingji_asset_diagnostics(app, phase);
    auto highlight = element(app, ".home-studio__highlights");
    for (auto node = highlight; node; node = node->parent())
    {
        unsigned depth = 0;
        for (auto child = highlight; child && child != node; child = child->parent()) ++depth;
        if (depth >= 16) break;
        const auto &css = node->css();
        const auto content = node->get_placement(), border = native_border_box(node);
        const auto parent = node->parent();
        const float base = parent ? parent->get_placement().width : app.content_width();
        const auto &font = css.get_font_metrics();
        std::snprintf(message, sizeof(message),
                      "BROWSER_FORMS DIAG ancestor phase=%s depth=%u tag=%s id=%.48s class=%.120s display=%d content100=%d,%d,%d,%d border100=%d,%d,%d,%d",
                      phase, depth, node->get_tagName(), node->get_attr("id", ""), node->get_attr("class", ""),
                      static_cast<int>(css.get_display()), css_hundredths(content.x), css_hundredths(content.y),
                      css_hundredths(content.width), css_hundredths(content.height), css_hundredths(border.x),
                      css_hundredths(border.y), css_hundredths(border.width), css_hundredths(border.height));
        log_line(message);
        diagnostic_length(app, depth, "width", css.get_width(), base);
        diagnostic_length(app, depth, "min-width", css.get_min_width(), base);
        diagnostic_length(app, depth, "max-width", css.get_max_width(), base);
        diagnostic_length(app, depth, "flex-basis", css.get_flex_basis(), base);
        const auto &margin = css.get_margins();
        std::snprintf(message, sizeof(message),
                      "BROWSER_FORMS DIAG metrics depth=%u font100=%d ch100=%d font-height100=%d ascent100=%d descent100=%d margin-predefined=%u,%u,%u,%u margin-predef=%d,%d,%d,%d flex-direction=%d align-items=%d align-self=%d",
                      depth, css_hundredths(css.get_font_size()), css_hundredths(font.ch_width),
                      css_hundredths(font.height), css_hundredths(font.ascent), css_hundredths(font.descent),
                      margin.left.is_predefined(), margin.right.is_predefined(), margin.top.is_predefined(),
                      margin.bottom.is_predefined(), margin.left.predef(), margin.right.predef(), margin.top.predef(),
                      margin.bottom.predef(), static_cast<int>(css.get_flex_direction()),
                      static_cast<int>(css.get_flex_align_items()), static_cast<int>(css.get_flex_align_self()));
        log_line(message);
        diagnostic_tracks(app, depth, css.get_grid_template_columns());
    }
    unsigned text_nodes = 0, render_text_leaves = 0;
    float longest_native = 0, maximum_dom_box = 0, maximum_line = 0;
    std::vector<litehtml::element::ptr> pending;
    if (highlight) pending.push_back(highlight);
    while (!pending.empty())
    {
        const auto node = pending.back(); pending.pop_back();
        if (node->is_text())
        {
            ++text_nodes;
            std::string value; node->get_text(value);
            const auto owner = node->parent();
            const float measured = owner ? app.container_.text_width(value.c_str(), owner->css().get_font()) : 0;
            longest_native = std::max(longest_native, measured);
            maximum_dom_box = std::max(maximum_dom_box, node->get_placement().width);
            std::snprintf(message, sizeof(message),
                          "BROWSER_FORMS DIAG text phase=%s index=%u bytes=%u native-width100=%d placement-width100=%d font100=%d sample=%.120s",
                          phase, text_nodes, static_cast<unsigned>(value.size()), css_hundredths(measured),
                          css_hundredths(node->get_placement().width), owner ? css_hundredths(owner->css().get_font_size()) : 0,
                          value.c_str());
            log_line(message);
        }
        pending.insert(pending.end(), node->children().begin(), node->children().end());
    }
    std::vector<std::shared_ptr<litehtml::render_item>> render_pending;
    if (highlight && highlight->get_render_item()) render_pending.push_back(highlight->get_render_item());
    while (!render_pending.empty())
    {
        const auto render = render_pending.back(); render_pending.pop_back();
        if (render->src_el()->is_text() && render->children().empty())
        {
            ++render_text_leaves;
            maximum_line = std::max(maximum_line, render->pos().width);
        }
        render_pending.insert(render_pending.end(), render->children().begin(), render->children().end());
    }
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS DIAG text-summary phase=%s dom-text-nodes=%u render-text-leaves=%u max-native-run100=%d max-dom-box100=%d max-render-line100=%d",
                  phase, text_nodes, render_text_leaves, css_hundredths(longest_native), css_hundredths(maximum_dom_box),
                  css_hundredths(maximum_line));
    log_line(message);
    diagnostic_intro_text(app, phase, ".home-studio__intro");
    diagnostic_intro_text(app, phase, ".home-studio__description");
    diagnostic_intro_text(app, phase, ".home-studio__intro .home-actions");
    diagnostic_intro_text(app, phase, ".home-studio__intro .home-actions a");
}

bool grid_check(const char *name, bool ok)
{
    char message[240];
    std::snprintf(message, sizeof(message), "BROWSER_FORMS GRID check-%s %s\n", ok ? "pass" : "fail", name);
    xapi_OutputSerial(message);
    return ok;
}

bool grid_actual_window(BrowserApp &app, const char *phase, int expected_content_width)
{
    unsigned long long width = 0, height = 0;
    xapi_GetWindowSize(app.window_, &width, &height);
    char message[320];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS GRID window phase=%s native=%llu,%llu app=%d,%d content=%d,%d\n",
                  phase, static_cast<unsigned long long>(width), static_cast<unsigned long long>(height),
                  app.window_width_, app.window_height_, app.content_width(), app.content_height());
    xapi_OutputSerial(message);
    const bool actual = width == static_cast<unsigned long long>(app.window_width_) &&
        height == static_cast<unsigned long long>(app.window_height_) && height == BROWSER_HEIGHT &&
        app.content_width() == expected_content_width;
    grid_check(phase, actual);
    if (actual && std::strcmp(phase, "narrow") == 0)
        xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS GRID actual-narrow-window\n"));
    return actual;
}

void grid_snapshot(BrowserApp &app, const litehtml::element::ptr &container, const std::string &name, bool bottom = false)
{
    if (container)
    {
        const auto box = native_border_box(container);
        app.scroll_y_ = std::max(0, static_cast<int>(bottom ? box.bottom() - app.content_height() + 60 : box.y - 80));
        app.clamp_scroll();
        app.invalidate_content();
    }
    snapshot(app, name.c_str());
}

bool grid_section(BrowserApp &app, const char *phase, const char *selector, const char *tag,
                  unsigned count, unsigned columns, float column_gap, float row_gap, const char *label,
                  float expected_container_width = 0)
{
    const auto container = element(app, selector);
    std::vector<litehtml::element::ptr> items;
    if (container)
        for (const auto &child : container->children())
            if (child->get_tagName() && std::strcmp(child->get_tagName(), tag) == 0) items.push_back(child);
    const auto content = container ? container->get_placement() : litehtml::position();
    const float track = (content.width - (columns - 1) * column_gap) / columns;
    bool correct = container && items.size() == count && track > 0 && content.x >= -2 &&
        content.right() <= app.content_width() + 2 &&
        (expected_container_width == 0 || near_value(content.width, expected_container_width, 2));
    float previous_bottom = 0, row_y = 0, row_bottom = 0;
    std::vector<litehtml::position> boxes;
    char message[480];
    std::snprintf(message, sizeof(message),
                  "BROWSER_FORMS GRID tracks phase=%s selector=%s items=%u columns=%u units=1/100px content100=%d,%d,%d,%d track100=%d gap100=%d,%d\n",
                  phase, selector, static_cast<unsigned>(items.size()), columns, css_hundredths(content.x),
                  css_hundredths(content.y), css_hundredths(content.width), css_hundredths(content.height),
                  css_hundredths(track), css_hundredths(column_gap), css_hundredths(row_gap));
    xapi_OutputSerial(message);
    for (unsigned index = 0; index < items.size(); ++index)
    {
        const auto box = native_border_box(items[index]);
        if (index % columns == 0)
        {
            if (index) previous_bottom = row_bottom;
            row_y = box.y;
            row_bottom = box.bottom();
            if (index) correct = correct && near_value(row_y, previous_bottom + row_gap, 2);
        }
        row_bottom = std::max(row_bottom, box.bottom());
        correct = correct && browser_form_visible(items[index]) && box.height > 0 &&
            near_value(box.width, track, 2) && near_value(box.y, row_y, 2) &&
            near_value(box.x, content.x + (index % columns) * (track + column_gap), 2) &&
            box.x >= content.x - 2 && box.right() <= content.right() + 2 && box.right() <= app.content_width() + 2;
        for (const auto &previous : boxes) correct = correct && !box.does_intersect(&previous);
        boxes.push_back(box);
        std::snprintf(message, sizeof(message),
                      "BROWSER_FORMS GRID item phase=%s selector=%s index=%u border100=%d,%d,%d,%d class=%s\n",
                      phase, selector, index, css_hundredths(box.x), css_hundredths(box.y),
                      css_hundredths(box.width), css_hundredths(box.height), items[index]->get_attr("class", ""));
        xapi_OutputSerial(message);
    }
    const std::string check_name = std::string(phase) + ":" + selector;
    grid_check(check_name.c_str(), correct);
    const std::string screenshot = std::string("xingji-grid-") + phase + "-" + label;
    grid_snapshot(app, container, screenshot);
    if (container && native_border_box(container).height > app.content_height() - 120)
        grid_snapshot(app, container, screenshot + "-bottom", true);
    return correct;
}

bool xingji_grid_page(BrowserApp &app, const char *phase, int width)
{
    xingji_readonly_diagnostics(app, phase);
    const bool actual = grid_actual_window(app, phase, width);
    const bool narrow = width <= 640;
    const float expected_content = width - 2 * std::clamp(width * .06f, 24.f, 112.f);
    // These are the original page rules at 1010px and 600px. In particular,
    // its 1024px media query already makes partners two columns on the wide
    // test window; footer changes at 768px and products at 640px.
    const bool products = grid_section(app, phase, ".home-products", "article", 4, narrow ? 1 : 2,
                                       narrow ? 24 : 28, narrow ? 24 : 28, "products", expected_content);
    const bool footer = grid_section(app, phase, ".site-footer__guides", "nav", 4, width <= 768 ? 2 : 4,
                                     width <= 768 ? 24 : 36, width <= 768 ? 32 : 36, "footer", expected_content);
    const bool highlights = grid_section(app, phase, ".home-studio__highlights", "div", 4, 2,
                                         narrow ? 20 : 32, narrow ? 28 : 32, "highlights", expected_content);
    const bool partners = grid_section(app, phase, ".home-partners", "a", 4, 2,
                                       narrow ? 16 : 24, narrow ? 16 : 24, "partners", expected_content);
    const bool complete = actual && products && footer && highlights && partners;
    if (complete)
    {
        char message[160];
        std::snprintf(message, sizeof(message), "BROWSER_FORMS GRID %s-complete\n", phase);
        xapi_OutputSerial(message);
    }
    return complete;
}

void local_grid_probe(BrowserApp &app)
{
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS GRID FIXTURE begin\n"));
    load(app, origin() + "/grid-layout");
    const bool dom = element(app, "#grid-fr") && element(app, "#grid-span") && element(app, "#grid-full") &&
        element(app, "#grid-fixed") && element(app, "#grid-double");
    check("grid-native-fixture-dom", dom);
    if (!dom)
    {
        xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS GRID FIXTURE end\n"));
        return;
    }
    const bool regular = grid_section(app, "fixture", "#grid-fr", "div", 4, 2, 12, 12, "repeat-fr");
    check("grid-native-repeat-minmax-fr-and-gaps", regular);
    const auto container = element(app, "#grid-span")->get_placement();
    const auto full = native_border_box(element(app, "#grid-full"));
    const auto fixed = native_border_box(element(app, "#grid-fixed"));
    const auto two = native_border_box(element(app, "#grid-double"));
    const bool span = near_value(full.x, container.x) && near_value(full.width, 400) &&
        near_value(fixed.x, container.x) && near_value(fixed.width, 100) && near_value(two.width, 290) &&
        near_value(two.x, fixed.right() + 10) && near_value(fixed.y, full.bottom() + 10) &&
        near_value(two.y, fixed.y) && !two.does_intersect(&full) && !two.does_intersect(&fixed);
    check("grid-native-full-line-and-span-placement", span);
    const bool painted = pixel_near(fixture_pixel(app, "#grid-a", .5f, .5f), 255, 0, 0, 1) &&
        pixel_near(fixture_pixel(app, "#grid-b", .5f, .5f), 0, 255, 0, 1) &&
        pixel_near(fixture_pixel(app, "#grid-c", .5f, .5f), 0, 0, 255, 1) &&
        pixel_near(fixture_pixel(app, "#grid-d", .5f, .5f), 204, 0, 255, 1);
    check("grid-native-fixture-actual-pixels", painted);
    snapshot(app, "grid-layout-fixture");
    if (regular && span && painted) xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS GRID fixture-complete\n"));
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS GRID FIXTURE end\n"));
}

void xingji_grid_probe(BrowserApp &wide)
{
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS GRID begin\n"));
    const bool wide_ok = xingji_grid_page(wide, "wide", 1010);
    bool narrow_ok = false;
    {
        BrowserApp narrow;
        struct RestoreWide
        {
            BrowserApp &wide;
            BrowserApp &narrow;
            ~RestoreWide()
            {
                if (narrow.window_) xapi_CloseWindow(narrow.window_);
                narrow.window_ = 0;
                g_app = &wide;
            }
        } restore {wide, narrow};
        // Create a real native 614px client surface, not a fake viewport in
        // the still-wide window. The production resize handler then consumes
        // the dimensions queried from that actual surface before navigation.
        grid_next_window_width = 614;
        grid_next_window_height = BROWSER_HEIGHT;
        narrow.initialize_window();
        unsigned long long width = 0, height = 0;
        xapi_GetWindowSize(narrow.window_, &width, &height);
        narrow.enqueue_message(MSG_RESIZE, width, height);
        narrow.drain_messages();
        if (narrow.window_ && width == 614 && height == BROWSER_HEIGHT)
        {
            load(narrow, "https://www.xingjisoft.com/", false);
            xapi_SetWindowTitle(narrow.window_, const_cast<char *>("XINGJI Grid - actual 600px"));
#ifdef BROWSER_FORMS_LIVE_MODULES
            xingji_modules_probe(narrow);
#endif
            const bool body = xingji_body_text(narrow, "#home-title", "XJ380 现在开源", "xingji-grid-narrow-body");
            narrow_ok = xingji_grid_page(narrow, "narrow", 600) && body;
        }
        else grid_check("actual-native-narrow-window-created", false);
    }
    unsigned long long restored_width = 0, restored_height = 0;
    xapi_GetWindowSize(wide.window_, &restored_width, &restored_height);
    wide.enqueue_message(MSG_RESIZE, restored_width, restored_height);
    wide.drain_messages();
    wide.invalidate_all();
    wide.render();
    const bool restored = grid_actual_window(wide, "restored-wide", 1010);
    if (wide_ok && narrow_ok && restored) xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS GRID complete\n"));
}

#ifdef BROWSER_FORMS_DIAG_XINGJI
void diagnostic_snapshot(const char *name)
{
    // Capture the frame already produced by the ordinary application loop.
    // Diagnostics never force a reflow or draw to change the measured state.
    const std::string message = "BROWSER_FORMS SNAPSHOT " + std::string(name) + "\n";
    xapi_OutputSerial(const_cast<char *>(message.c_str()));
    for (unsigned i = 0; i < 25; ++i) xapi_Sleep(100);
}

void xingji_diagnostic_probe(BrowserApp &wide)
{
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS DIAG begin read-only collection; NOT milestone verification\n"));
    bool ready = false;
    for (unsigned attempt = 0; attempt < 60 && !ready; ++attempt)
    {
        ready = browser_fetch_url(origin() + "/ready").ok;
        if (!ready) xapi_Sleep(250);
    }
    check("diagnostic-network-ready", ready);
    if (!ready) return;
    load(wide, "https://www.xingjisoft.com/", false);
    xingji_readonly_diagnostics(wide, "diagnostic-wide");
    diagnostic_snapshot("xingji-diagnostic-wide");
    {
        BrowserApp narrow;
        struct Restore
        {
            BrowserApp &wide, &narrow;
            ~Restore()
            {
                if (narrow.window_) xapi_CloseWindow(narrow.window_);
                narrow.window_ = 0;
                g_app = &wide;
            }
        } restore {wide, narrow};
        grid_next_window_width = 614;
        grid_next_window_height = BROWSER_HEIGHT;
        narrow.initialize_window();
        unsigned long long width = 0, height = 0;
        xapi_GetWindowSize(narrow.window_, &width, &height);
        narrow.enqueue_message(MSG_RESIZE, width, height);
        narrow.drain_messages();
        check("diagnostic-actual-narrow-window-created", width == 614 && height == BROWSER_HEIGHT);
        if (width == 614 && height == BROWSER_HEIGHT)
        {
            load(narrow, "https://www.xingjisoft.com/", false);
            xingji_readonly_diagnostics(narrow, "diagnostic-narrow");
            diagnostic_snapshot("xingji-diagnostic-narrow");
        }
    }
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS DIAG complete\n"));
}
#endif
#endif

void live_probe(BrowserApp &app, bool require_svg_next = false)
{
    xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS LIVE begin\n"));
#ifdef BROWSER_FORMS_LIVE_HTTP
    load(app, "http://www.baidu.com/", false);
#else
    load(app, "https://www.baidu.com/", false);
#endif
    char message[2048];
    live_resource_diagnostics(app);
    live_memory_diagnostics(app, "live-load-end");
    if (!app.document_ || !live_search_input(app))
    {
        const auto *response = app.find_cached_resource(app.current_url_);
        const bool script_required = response && find_case_insensitive(response->body, "<script") != std::string::npos;
        const bool inert_controls = app.document_ && !app.forms_.controls.empty();
        std::snprintf(message, sizeof(message),
                      "BROWSER_FORMS LIVE %s url=%s status=%d bytes=%llu error=%lld tls=%u detail=%s\n",
                      inert_controls ? "script-dom-incomplete" : script_required ? "script-required" : "unavailable",
                      app.current_url_.c_str(),
                      response ? response->status_code : 0,
                      static_cast<unsigned long long>(response ? response->body.size() : 0),
                      app.failure_code_, app.failure_tls_, app.failure_detail_.c_str());
        xapi_OutputSerial(message);
        for (const auto &control : app.forms_.controls)
        {
            const auto box = control.element->get_placement();
            std::snprintf(message, sizeof(message),
                          "BROWSER_FORMS LIVE native-control id=%s name=%s type=%s visible=%u box=%d,%d,%d,%d\n",
                          control.element->get_attr("id", ""), control.name.c_str(), control.type.c_str(),
                          browser_form_visible(control.element), static_cast<int>(box.x), static_cast<int>(box.y),
                          static_cast<int>(box.width), static_cast<int>(box.height));
            xapi_OutputSerial(message);
        }
        if (response && response->body.size() <= 768)
        {
            std::string diagnostic = response->body;
            for (char &ch : diagnostic) if (static_cast<unsigned char>(ch) < 32) ch = ' ';
            std::snprintf(message, sizeof(message), "BROWSER_FORMS LIVE response-body %s\n", diagnostic.c_str());
            xapi_OutputSerial(message);
        }
        snapshot(app, "baidu-unavailable");
        // Exercise the alternate URL supplied by the site's noscript markup as
        // an explicit navigation. Product HTTPS redirect policy stays intact.
        const bool alternate = app.current_url_.find("https://www.baidu.com/") == 0 && response &&
            response->body.size() < 1024 && response->body.find("http://www.baidu.com/") != std::string::npos;
        if (!alternate) return;
        xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS LIVE explicit-http-alternate\n"));
        load(app, "http://www.baidu.com/", false);
        if (!app.document_ || !live_search_input(app))
        {
            xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS LIVE http-alternate-unavailable\n"));
            snapshot(app, "baidu-http-unavailable");
            return;
        }
    }
    const auto input = live_search_input(app);
    if (!live_check("visible-editable-search-control", bool(input)) || !click_element(app, input)) return;
    select_all(app);
    type_utf8(app, "星际工作室");
    if (!live_check("chinese-input", std::string(input->get_attr("value", "")) == "星际工作室")) return;
    snapshot(app, "baidu-input");
    const auto search_url = app.current_url_;
    if (const auto button = live_search_button(app)) click_element(app, button);
    else
    {
        app.enqueue_message(MSG_SPCHAR, 0, '\n');
        app.drain_messages();
    }
    const auto submit_started = browser_http_now_ms();
    while (!app.load_pending_ && app.current_url_ == search_url &&
           browser_http_now_ms() - submit_started < 3000) tick(app);
    if (!live_check("search-submitted-by-control", app.load_pending_ || app.current_url_ != search_url))
    {
        live_memory_diagnostics(app, "search-submit-failed", true);
        return;
    }
    settle(app, false);
    const auto url = app.current_url_;
    const auto text = app.page_text_;
    const bool challenge = url.find("wappass.baidu.com") != std::string::npos ||
        url.find("captcha") != std::string::npos || text.find("百度安全验证") != std::string::npos ||
        text.find("安全验证") != std::string::npos || text.find("完成验证") != std::string::npos;
    const bool results = !app.page_failed_ && app.document_ && !challenge &&
        url.find("baidu.com/s?") != std::string::npos &&
        (element(app, "#content_left") || element(app, "#page") || element(app, ".result"));
    std::snprintf(message, sizeof(message), "BROWSER_FORMS LIVE %s url=%s bytes=%llu error=%lld\n",
                  challenge ? "challenge" : results ? "results" : app.page_failed_ ? "network-failure" : "unconfirmed",
                  url.c_str(), static_cast<unsigned long long>(text.size()), app.failure_code_);
    xapi_OutputSerial(message);
    snapshot(app, challenge ? "baidu-challenge" : "baidu-response");
    if (!results)
    {
        live_memory_diagnostics(app, "results-unconfirmed", true);
        return;
    }
    live_resource_diagnostics(app);
    // Exercise the actual pager before leaving the results. Back reloads can
    // independently receive a server security challenge, as QEMU12 recorded.
    const auto next = visible_pagination_control(app, require_svg_next);
    if (next)
    {
        std::string label;
        next->get_text(label);
        std::snprintf(message, sizeof(message), "BROWSER_FORMS LIVE pagination-control label=%s href=%s\n",
                      trim_copy(label).c_str(), next->get_attr("href", ""));
        xapi_OutputSerial(message);
    }
    bool clicked = false;
    if (require_svg_next && next)
    {
        const auto svg = next->select_one("svg");
        const bool visible = svg && browser_form_visible(svg);
        if (live_check("svg-next-has-native-layout", visible))
        {
            const auto box = svg->get_placement();
            std::snprintf(message, sizeof(message), "BROWSER_FORMS LIVE svg-next-visible box=%d,%d,%d,%d\n",
                          static_cast<int>(box.x), static_cast<int>(box.y),
                          static_cast<int>(box.width), static_cast<int>(box.height));
            xapi_OutputSerial(message);
            // The SVG center must route to the actual next anchor, whether
            // the renderer reports the SVG, one of its paths, or the anchor.
            clicked = click_element(app, next, "baidu-svg-next-control", svg);
            if (clicked) xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS LIVE svg-next-clicked\n"));
        }
    }
    else if (next) clicked = click_element(app, next, "baidu-pagination-control");
    if (!clicked)
    {
        xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS LIVE pagination-unavailable\n"));
        live_memory_diagnostics(app, "pagination-unavailable", true);
        return;
    }
    settle(app, false);
    const bool paged = app.document_ && !app.page_failed_ && app.current_url_ != url &&
        app.current_url_.find("baidu.com/s?") != std::string::npos &&
        app.current_url_.find("pn=") != std::string::npos &&
        (element(app, "#content_left") || element(app, ".result"));
    std::snprintf(message, sizeof(message), "BROWSER_FORMS LIVE pagination-%s url=%s\n",
                  paged ? "opened" : "failed", app.current_url_.c_str());
    xapi_OutputSerial(message);
    snapshot(app, "baidu-page-two");
    if (!paged)
    {
        live_memory_diagnostics(app, "pagination-failed", true);
        return;
    }
    live_resource_diagnostics(app);
    const auto page_two_url = app.current_url_;
    auto first_result = element(app, "#content_left h3 a");
    if (!first_result) first_result = element(app, ".result h3 a");
    if (!first_result || !click_element(app, first_result, "baidu-page-two-result"))
    {
        xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS LIVE result-link-unavailable\n"));
        return;
    }
    settle(app, false);
    const bool redirect_placeholder = app.current_url_.find("baidu.com/link?") != std::string::npos;
    const bool result_challenge = app.page_text_.find("安全验证") != std::string::npos ||
                                  app.current_url_.find("wappass.baidu.com") != std::string::npos;
    const bool opened_result = app.document_ && !app.page_failed_ && app.current_url_ != page_two_url &&
        !redirect_placeholder && !result_challenge && app.page_text_.size() >= 32;
    std::snprintf(message, sizeof(message), "BROWSER_FORMS LIVE result-link-%s url=%s\n",
                  opened_result ? "opened" : "failed", app.current_url_.c_str());
    xapi_OutputSerial(message);
    snapshot(app, "baidu-result-link");
    if (!opened_result) live_memory_diagnostics(app, "result-link-failed", true);
    if (opened_result) xapi_OutputSerial(const_cast<char *>("BROWSER_FORMS LIVE complete\n"));
}
#endif
} // namespace

extern "C" int browser_forms_probe(int, char **, char **) asm("_Z4mainiPPcS0_");
extern "C" int browser_forms_probe(int, char **, char **)
{
    try
    {
        native_tls_probe();
        check("authenticate-disposable-user",
              static_cast<long long>(xapi_UserLogin(const_cast<char *>("browserprobe"),
                                                   const_cast<char *>("FormsProbe123"))) == 0);
        BrowserApp app;
        app.initialize_window();
        check("native-window-created", app.window_ != 0);
#ifdef BROWSER_FORMS_DIAG_XINGJI
        xingji_diagnostic_probe(app);
#else
        local_probe(app);
        local_script_probe(app);
#ifdef BROWSER_FORMS_LIVE_MODULES
        local_module_probe(app);
#endif
        native_math_probe(app);
#ifdef BROWSER_FORMS_LIVE_CSS
        local_css_paint_probe(app);
#endif
#ifdef BROWSER_FORMS_LIVE_GRID
        local_grid_probe(app);
#endif
        char local_message[128];
        std::snprintf(local_message, sizeof(local_message), "BROWSER_FORMS LOCAL COMPLETE failures=%u\n", failures);
        xapi_OutputSerial(local_message);
#ifdef BROWSER_FORMS_LIVE
#ifdef BROWSER_FORMS_LIVE_LAYOUT
        xingji_body_probe(app);
#ifdef BROWSER_FORMS_LIVE_GRID
        xingji_grid_probe(app);
#endif
        live_probe(app, true);
#else
        live_probe(app);
#endif
#endif
#endif
        g_app = nullptr;
        browser_http_close_idle();
        xapi_CloseWindow(app.window_);
    }
    catch (const std::exception &error)
    {
        ++failures;
        xapi_OutputSerial(const_cast<char *>(error.what()));
    }
    catch (...) { ++failures; }
    char message[128];
    std::snprintf(message, sizeof(message), "BROWSER_FORMS COMPLETE failures=%u\n", failures);
    xapi_OutputSerial(message);
    return failures ? 1 : 0;
}
