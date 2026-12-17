#pragma once

// Included with the other BrowserApp implementations inside browser_app.cpp.
static std::string download_size(unsigned long long bytes)
{
    if (bytes < 1024) return std::to_string(bytes) + " B";
    const bool mib = bytes >= 1024 * 1024;
    const auto tenths = bytes * 10 / (mib ? 1024 * 1024 : 1024);
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + (mib ? " MiB" : " KiB");
}

void BrowserApp::follow_link(const std::string &url, litehtml::element::const_ptr element, bool save)
{
    if (url.empty()) return;
    while (element && !element->get_attr("href")) element = element->parent();
    const char *name = element ? element->get_attr("download") : nullptr;
    if (name && !browser_same_origin(current_url_, url) && lower_copy(url.substr(0, 5)) != "data:")
        name = nullptr;
    navigate_to(url, BrowserNavReason::Normal, name ? name : save ? "" : nullptr);
}

void BrowserApp::download_at(int x, int y)
{
    if (!document_ || page_failed_ || loading_ || load_pending_ || !hit_content_area(x, y)) return;
    const auto layout = chrome_layout();
    if (popup_ != BrowserPopup::None || (find_visible_ && layout.find.contains(x, y)) ||
        (notice_visible() && layout.banner.contains(x, y))) return;
    litehtml::position::vector redraw;
    const int cx = x - content_x(), cy = y - content_y();
    document_->on_mouse_over(cx, cy + scroll_y_, cx, cy, redraw);
    if (!redraw.empty()) invalidate_content();
    auto element = document_->get_over_element();
    auto url = href_from_element(element);
    if (url.empty())
    {
        while (element && std::strcmp(element->get_tagName(), "img")) element = element->parent();
        if (element) url = resolve_url(element->get_attr("src", ""), base_url_);
    }
    follow_link(url, element, true);
}

bool BrowserApp::confirm_download(const std::string &name, unsigned long long total)
{
    // Keep this response open while asking, including for single-use URLs.
    // Pump only the existing fetch-safe input path, never page script or layout.
    if (!continue_fetch()) return false;
    download_state_ = DownloadState::Confirm;
    download_notice_ = std::string(browser_tr("browser.download.prompt", "保存到 Downloads？")) + " " + name;
    if (total) download_notice_ += "  (" + download_size(total) + ")";
    notice_dismissed_ = false;
    download_paint_ms_ = 0;
    download_percent_ = -1;
    render_header();
    render_overlays();
    xapi_RefreshWindow(window_);
    const auto started = browser_http_now_ms();
    while (download_state_ == DownloadState::Confirm)
    {
        if (!continue_fetch() || browser_http_now_ms() - started >= 90000) return false;
        if (download_state_ == DownloadState::Confirm) xapi_Sleep(BROWSER_LOOP_SLEEP_MS);
    }
    return download_state_ == DownloadState::Saving && !cancelled_ && loading_serial_ == navigation_serial_;
}

void BrowserApp::download_progress(const BrowserDownload &download)
{
    const auto now = browser_http_now_ms();
    if (download_paint_ms_ && now - download_paint_ms_ < 100) return;
    download_paint_ms_ = now;
    const auto label = browser_tr("browser.download.saving", "正在下载");
    set_status(label);
    download_notice_ = std::string(label) + "  " + download_size(download.bytes);
    if (download.total)
    {
        download_percent_ = static_cast<int>(download.bytes * 100 / download.total);
        download_notice_ += " / " + download_size(download.total) + "  (" + std::to_string(download_percent_) + "%)";
    }
    download_notice_ += "  " + download.path.substr(download.path.rfind('/') + 1);
    invalidate_header();
}

void BrowserApp::download_result(const BrowserDownload &download, const BrowserFetchResult &response)
{
    if (download.cleanup_failed)
    {
        download_state_ = DownloadState::Failed;
        download_notice_ = std::string(browser_tr("browser.download.incomplete", "未能删除不完整的文件")) +
                           " " + download.path;
    }
    else if (response.cancelled || cancelled_)
    {
        download_state_ = DownloadState::Cancelled;
        download_notice_ = browser_tr("browser.download.cancelled", "下载已取消");
    }
    else if (response.ok && download.selected && !download.file_error)
    {
        download_state_ = DownloadState::Saved;
        download_notice_ = std::string(browser_tr("browser.download.saved", "已保存到")) + " " + download.path +
                           "  (" + download_size(download.bytes) + ")";
    }
    else
    {
        download_state_ = DownloadState::Failed;
        download_notice_ = std::string(browser_tr("browser.download.failed", "下载失败")) + " · ";
        if (download.file_error)
            download_notice_ += std::string(browser_tr("browser.download.write_error", "无法写入 Downloads")) +
                                " (" + std::to_string(download.file_error) + ")";
        else if (response.ok)
            download_notice_ += "HTTP " + std::to_string(response.status_code);
        else if (!response.error_code && !response.error.empty())
            download_notice_ += response.error;
        else
            download_notice_ += browser_fetch_error_message(response.error_code, response.tls_failure, g_browser_language);
    }
    notice_dismissed_ = false;
    log_line(download_notice_);
    set_status(download_notice_);
    invalidate_header();
}
