// Run the actual hosted browser and native HTTP/TLS against local encrypted peers.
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
#include "runtime_probe_report.h"

#define BROWSER_APP_TESTING
#define private public
#include "../user/browser/browser_app.cpp"
#undef private

#ifndef BROWSER_TLS13_PORT
#error TLS fixture ports are required
#endif

namespace
{
unsigned failures;

void check(const char *name, bool ok, const BrowserFetchResult *response = nullptr)
{
    char message[512];
    std::snprintf(message, sizeof(message), "BROWSER_HTTPS %s %s status=%d error=%lld %s\n",
                  ok ? "PASS" : "FAIL", name, response ? response->status_code : 0,
                  response ? response->error_code : 0, response ? response->error.c_str() : "");
    xapi_OutputSerial(message);
    probe_report::append(message);
    if (!ok) ++failures;
    if (!ok) probe_report::save("/browser-https-result.txt");
}

std::string url(unsigned port, const char *path)
{
    return "https://10.0.2.2:" + std::to_string(port) + path;
}

void fetch_check(unsigned port, const char *path, const char *name, bool expected)
{
    browser_http_close_idle();
    BrowserFetchOptions options;
    options.max_retries = 0;
    const auto response = browser_fetch_url(url(port, path), options);
    browser_http_close_idle();
    check(name, response.ok == expected && (!expected || response.body.find("encrypted page") != std::string::npos),
          &response);
}

void probe()
{
    BrowserApp app;
    app.initialize_window();
    bool ready = false;
    for (unsigned i = 0; i < 60 && !ready; ++i)
    {
        const auto response = browser_fetch_url("http://10.0.2.2:" + std::to_string(BROWSER_PLAIN_PORT) + "/ready");
        ready = response.ok;
        if (!ready) xapi_Sleep(250);
    }
    check("network-ready", ready);
    if (!ready) return;
    fetch_check(BROWSER_TLS13_PORT, "/page", "tls13-fragmented-chain", true);
    fetch_check(BROWSER_TLS12_PORT, "/page", "tls12-fragmented-chain", true);
    fetch_check(BROWSER_TLS13_PORT, "/framed-close", "tls13-framed-abrupt-close", true);
    fetch_check(BROWSER_TLS13_PORT, "/truncated", "tls13-truncation-rejected", false);
    fetch_check(BROWSER_TLS13_PORT, "/unframed-close", "tls13-unframed-abrupt-close-rejected", false);
    BrowserFetchOptions image;
    const auto recovered = browser_fetch_url(url(BROWSER_TLS13_PORT, "/stalled-image"), image);
    bool matches = recovered.body.size() == 2361041;
    for (std::size_t i = 0; matches && i < recovered.body.size(); ++i)
        matches = static_cast<unsigned char>(recovered.body[i]) == i % 251;
    check("tls13-stalled-image-range-recovery",
          recovered.ok && recovered.status_code == 200 && recovered.attempts == 4 &&
          recovered.content_type == "image/png" && matches, &recovered);
    for (unsigned port : {BROWSER_TLS13_PORT, BROWSER_TLS12_PORT})
    {
        app.navigate_to(url(port, "/page"));
        app.load_current_url();
        app.drain_messages();
        app.render();
        const auto started = browser_http_now_ms();
        while (app.resources_pending() && browser_http_now_ms() - started < 10000)
        {
            app.drain_messages();
            app.pump_resources();
            if (app.need_redraw_) app.render();
            xapi_Sleep(1);
        }
        check(port == BROWSER_TLS13_PORT ? "browser-tls13-page" : "browser-tls12-page",
              app.current_url_ == url(port, "/page") && app.document_serial_ == app.navigation_serial_ &&
              app.document_ && app.page_text_.find("encrypted page") != std::string::npos &&
              browser_parser_live_allocations() == 0);
        check(port == BROWSER_TLS13_PORT ? "tls13-main-document-security-state" : "tls12-main-document-security-state",
              app.page_secure_ && !app.page_failed_);
        char state[512];
        std::snprintf(state, sizeof(state), "BROWSER_HTTPS APP_STATE loading=%d pending=%d resources=%d status=%s current=%s\n",
                      app.loading_, app.load_pending_, app.resources_pending(), app.status_, app.current_url_.c_str());
        xapi_OutputSerial(state);
    }
    app.execute_command(BrowserCommand::SiteInfo);
    app.render();
    check("verified-connection-popover", app.popup_ == BrowserPopup::SiteInfo && app.page_secure_);
    xapi_OutputSerial(const_cast<char *>("BROWSER_HTTPS SNAPSHOT\n"));
    for (unsigned i = 0; i < 30; ++i) xapi_Sleep(100);
    g_app = nullptr;
    browser_http_close_idle();
    xapi_CloseWindow(app.window_);
}
} // namespace

extern "C" int browser_https_probe(int, char **, char **) asm("_Z4mainiPPcS0_");
extern "C" int browser_https_probe(int, char **, char **)
{
    try { probe(); }
    catch (const std::exception &error) { ++failures; xapi_OutputSerial(const_cast<char *>(error.what())); }
    catch (...) { ++failures; }
    char message[120];
    std::snprintf(message, sizeof(message), "BROWSER_HTTPS COMPLETE failures=%u\n", failures);
    probe_report::append(message);
    bool saved = probe_report::save("/browser-https-result.txt");
    xapi_Sleep(200);
    xapi_OutputSerial(message);
    return failures || !saved ? 1 : 0;
}
