#include "browser_fetch.h"
#include "browser_download.h"
#include "browser_http_bridge.h"
#include "browser_retry.h"
#include "browser_cookies.h"
#include "browser_content_encoding.h"

#include <cctype>
#include <cstdio>
#include <new>
#include <string>
#include <string_view>

namespace
{

constexpr long long FETCH_CANCELLED = -125;
constexpr long long FETCH_AGAIN = -11;
constexpr long long FETCH_ACCESS = -13;
constexpr long long FETCH_TIMEOUT = -110;
constexpr long long FETCH_TOO_LARGE = -90;
constexpr unsigned int TLS_FAILURE_TRUST = 1;
constexpr unsigned int HTTP_COMPLETE = 5;
constexpr unsigned int HTTP_FAILED = 6;
constexpr unsigned int RESPONSE_HEADERS_MS = 30000;
constexpr unsigned int RESPONSE_BODY_IDLE_MS = 20000;
constexpr std::size_t MIN_RESUME_BYTES = 64 * 1024;
constexpr std::size_t RANGE_BYTES = 256 * 1024;
constexpr std::size_t MIN_RETRY_PROGRESS_BYTES = 32 * 1024;
constexpr unsigned int MAX_PROGRESS_RETRIES = 3;
browser_cookies::Jar cookie_jar;
static std::string trim_copy(const std::string &value)
{
    std::size_t start = 0, end = value.size();
    while (start < end && std::isspace(static_cast<unsigned char>(value[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
    return value.substr(start, end - start);
}

static std::string lower_copy(std::string value)
{
    for (char &ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

static bool normalize_url(const std::string &input, std::string &url)
{
    std::string text = trim_copy(input);
    if (text.empty() || text.size() >= 4096) return false;
    if (text.find("://") == std::string::npos) text = "https://" + text;
    const std::size_t scheme_end = text.find("://");
    const std::string scheme = lower_copy(text.substr(0, scheme_end));
    if (scheme != "http" && scheme != "https") return false;
    text.replace(0, scheme_end, scheme);
    const std::size_t authority = scheme_end + 3;
    const std::size_t path = text.find_first_of("/?#", authority);
    const std::size_t fragment = text.find('#', authority);
    const std::size_t end = fragment == std::string::npos ? text.size() : fragment;
    static const char hex[] = "0123456789ABCDEF";
    url.clear();
    for (std::size_t i = 0; i < end; ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        if (ch < 32 || ch == 127) return false;
        const bool in_path = path != std::string::npos && i >= path;
        if (ch >= 128 || ch == ' ')
        {
            // DNS names require IDNA. UTF-8 path/query bytes can be encoded
            // losslessly without changing existing percent escapes.
            if (!in_path) return false;
            url.push_back('%');
            url.push_back(hex[ch >> 4]);
            url.push_back(hex[ch & 15]);
        }
        else
            url.push_back(static_cast<char>(ch));
        if (url.size() >= 4096) return false;
    }
    return true;
}

static void parse_content_type(const std::string &header, BrowserFetchResult &result)
{
    const std::size_t semicolon = header.find(';');
    result.content_type = lower_copy(trim_copy(header.substr(0, semicolon)));
    std::size_t pos = semicolon;
    while (pos != std::string::npos && pos < header.size())
    {
        ++pos;
        const std::size_t key_start = pos;
        while (pos < header.size() && header[pos] != '=' && header[pos] != ';') ++pos;
        const std::string key = lower_copy(trim_copy(header.substr(key_start, pos - key_start)));
        if (pos == header.size()) break;
        if (header[pos] != '=') continue;
        ++pos;
        while (pos < header.size() && std::isspace(static_cast<unsigned char>(header[pos]))) ++pos;
        std::string value;
        if (pos < header.size() && (header[pos] == '\'' || header[pos] == '"'))
        {
            const char quote = header[pos++];
            bool closed = false;
            while (pos < header.size())
            {
                char ch = header[pos++];
                if (ch == quote) { closed = true; break; }
                if (ch == '\\' && pos < header.size()) ch = header[pos++];
                value.push_back(ch);
            }
            if (!closed) break;
            while (pos < header.size() && std::isspace(static_cast<unsigned char>(header[pos]))) ++pos;
            if (pos < header.size() && header[pos] != ';') break;
        }
        else
        {
            const std::size_t begin = pos;
            while (pos < header.size() && header[pos] != ';') ++pos;
            value = trim_copy(header.substr(begin, pos - begin));
        }
        if (key == "charset")
        {
            result.charset = lower_copy(trim_copy(value));
            return;
        }
        if (pos >= header.size()) break;
    }
}

class HttpRequest
{
public:
    HttpRequest() = default;
    HttpRequest(const HttpRequest &) = delete;
    HttpRequest &operator=(const HttpRequest &) = delete;
    BrowserHttpHandle handle = 0;
    ~HttpRequest() { close(); }
    void close()
    {
        if (handle) browser_http_close(handle);
        handle = 0;
    }
};

static void fail(BrowserFetchResult &result, long long code, unsigned int tls_failure = 0)
{
    result.ok = false;
    result.error_code = code;
    result.cancelled = code == FETCH_CANCELLED;
    result.error_summary = browser_fetch_error_message(code, tls_failure);
    result.error = result.error_summary;
    if (result.tls_state)
    {
        // Keep native TLS diagnostics before Close destroys the request. This
        // string is written to serial.log, rather than exposed as UI controls.
        char diagnostic[192];
        std::snprintf(diagnostic, sizeof(diagnostic),
                      " [HTTP=%u TLS=%u failure=%u backend=%d verify=0x%x]",
                      result.http_state, result.tls_state, result.tls_failure,
                      result.tls_backend_error, result.tls_verify_flags);
        result.error += diagnostic;
    }
    result.body.clear();
}

static bool keep_running(const BrowserFetchOptions &options)
{
    return !options.keep_running || options.keep_running(options.user_data);
}

static long long read_header_at(BrowserHttpHandle handle, const char *name, unsigned int index, std::string &value)
{
    unsigned int required = 0;
    long long error = browser_http_header_at(handle, name, index, nullptr, 0, &required);
    if (error < 0) return error;
    if (!required || required > 8193) return FETCH_TOO_LARGE;
    value.resize(required);
    error = browser_http_header_at(handle, name, index, &value[0], required, &required);
    if (error < 0) return error;
    value.resize(required - 1);
    return 0;
}

static long long read_header(BrowserHttpHandle handle, const char *name, std::string &value)
{
    const auto error = read_header_at(handle, name, 0, value);
    return error == -2 ? 0 : error;
}

static bool strong_etag(const std::string &value)
{
    if (value.size() < 2 || value.front() != '"' || value.back() != '"') return false;
    for (std::size_t i = 1; i + 1 < value.size(); ++i)
    {
        const auto ch = static_cast<unsigned char>(value[i]);
        if (ch < 0x21 || ch == '"' || ch == 0x7f) return false;
    }
    return true;
}

} // namespace

unsigned long long browser_cookie_generation()
{
    return static_cast<unsigned long long>(cookie_jar.generation(browser_http_unix_seconds()));
}

std::string browser_document_cookie(const std::string &url)
{
    return cookie_jar.header(url, url, true, browser_http_unix_seconds(), false, true);
}

void browser_set_document_cookie(const std::string &url, const std::string &value)
{
    cookie_jar.store(url, value, browser_http_unix_seconds(), url, true, false, true);
}

struct BrowserFetchTask::Impl
{
    enum class Phase { Start, Read, Backoff, Done };
    BrowserFetchOptions options;
    BrowserFetchResult response;
    HttpRequest request;
    BrowserHttpInfo last_info {};
    bool have_info = false, body_started = false;
    std::string url, original_url;
    unsigned int redirects = 0;
    bool continuing_request = false, headers_collected = false, cookie_sensitive = false;
    bool redirected_cross_site = false;
    unsigned long long cookie_start_generation = 0;
    Phase phase = Phase::Start;
    unsigned int attempts = 0, retries = 0, displayed_seconds = ~0U;
    unsigned long long started = 0, hop_started = 0, retry_at = 0, last_progress_ms = 0;
    unsigned long long last_wire_bytes = 0;
    bool authorized = false;
    BrowserDownload *download = nullptr;
    bool checked_download = false, streaming = false;
    char ca_file[128] {};

    // Only a validated 206 may extend the prefix. Keep it separate from the
    // attempt result so a retry callback never sees a partially assembled body.
    struct Resume
    {
        std::string prefix, etag, content_type;
        std::size_t total = 0, begin = 0, end = 0; // end is exclusive.
        bool verified = false;
    } resume;
    bool resume_disabled = false;
    std::size_t resume_attempt_begin = 0;
    unsigned int progress_retries = 0;

    unsigned int attempt_limit() const
    {
        const auto limit = retries + 1 + ((resume.total && retries) || progress_retries ? MAX_PROGRESS_RETRIES : 0);
        return limit > attempts ? limit : attempts;
    }

    Impl(const std::string &input, const BrowserFetchOptions &value) : options(value)
    {
        if (options.top_level_navigation) download = options.download;
        retries = options.max_retries > 2 ? 2 : options.max_retries;
        if (!normalize_url(input, url) || !options.max_response_bytes)
        {
            fail(response, -22);
            phase = Phase::Done;
        }
        original_url = url;
    }

    void record_info(const BrowserHttpInfo &info)
    {
        last_info = info;
        have_info = true;
        response.status_code = static_cast<int>(info.status_code);
        response.http_state = info.state;
        response.tls_state = info.tls_state;
        response.tls_failure = info.tls_failure;
        response.tls_backend_error = info.tls_backend_error;
        response.tls_verify_flags = info.verify_flags;
        response.final_url = info.final_url;
    }

    void keep_prefix(const BrowserHttpInfo &info)
    {
        if (resume.total || resume_disabled || options.top_level_navigation ||
            info.status_code != 200 || !(info.flags & BROWSER_HTTP_LENGTH_KNOWN) ||
            response.body.size() < MIN_RESUME_BYTES || response.body.size() >= info.content_length ||
            info.content_length > options.max_response_bytes)
            return;
        std::string etag, encoding, content_type;
        if (read_header(request.handle, "ETag", etag) || !strong_etag(etag) ||
            read_header(request.handle, "Content-Encoding", encoding) ||
            (!encoding.empty() && lower_copy(encoding) != "identity") ||
            read_header(request.handle, "Content-Type", content_type))
            return;
        resume.total = static_cast<std::size_t>(info.content_length);
        resume.etag = std::move(etag);
        resume.content_type = std::move(content_type);
        resume.prefix.swap(response.body);
    }

    void observe_progress()
    {
        if (!request.handle) return;
        BrowserHttpInfo info {};
        if (browser_http_info(request.handle, &info) < 0) return;

        const unsigned long long now = browser_http_now_ms();
        if (now == ~0ULL) return;
        const bool wire_progress = info.body_bytes > last_wire_bytes;
        const bool first_headers = !body_started && (info.events & BROWSER_HTTP_HEADERS_READY);
        if (first_headers || wire_progress)
        {
            body_started = true;
            last_wire_bytes = info.body_bytes;
            last_progress_ms = now;
        }

        record_info(info);
    }

    void finish_error(long long error, unsigned int tls_failure = 0, bool body_idle = false)
    {
        BrowserHttpInfo info = last_info;
        bool info_valid = have_info;
        if (request.handle)
        {
            BrowserHttpInfo current {};
            if (browser_http_info(request.handle, &current) >= 0)
            {
                info = current;
                info_valid = true;
                record_info(current);
            }
        }
        const unsigned long long now = browser_http_now_ms();
        // Never replay a confirmed download or append a new response to it.
        if (download) download->discard();
        const bool retryable = !(download && download->selected) &&
                               browser_should_retry(error, response.tls_failure) && now != ~0ULL;
        bool retry = retryable && attempts <= retries;
        if (retry && body_idle && info_valid && request.handle)
            keep_prefix(info);
        // The ordinary budget still bounds connection failures. Grant additional
        // attempts only when this attempt added a meaningful, validated prefix.
        if (!retry && retryable && body_idle && retries && resume.total && resume.verified &&
            progress_retries < MAX_PROGRESS_RETRIES && resume.prefix.size() < resume.total &&
            resume.prefix.size() >= resume_attempt_begin + MIN_RETRY_PROGRESS_BYTES)
        {
            ++progress_retries;
            retry = true;
        }
        if (!retry) resume = {};
        fail(response, error, tls_failure);
        request.close();
        if (retry)
        {
            const unsigned int delay = browser_retry_delay_ms(attempts > 1 ? 1 : 0);
            retry_at = now + delay;
            phase = Phase::Backoff;
            displayed_seconds = (delay + 999) / 1000;
            notify(BrowserRetryStatus::Phase::Waiting, delay);
        }
        else
        {
            phase = Phase::Done;
        }
    }

    void notify(BrowserRetryStatus::Phase next, unsigned int remaining)
    {
        if (!options.retry_status) return;
        BrowserRetryStatus status;
        status.phase = next;
        status.attempt = attempts + 1;
        status.max_attempts = attempt_limit();
        status.remaining_ms = remaining;
        options.retry_status(response, status, options.user_data);
    }

    void start(bool new_attempt)
    {
        const auto now = browser_http_now_ms();
        if (now == ~0ULL) { finish_error(-5); return; }
        if (new_attempt)
        {
            ++attempts;
            resume_attempt_begin = resume.prefix.size();
            if (!resume.total)
            {
                url = original_url;
                redirects = 0;
                redirected_cross_site = false;
                authorized = false;
                ca_file[0] = 0;
            }
            response = BrowserFetchResult();
            response.attempts = attempts;
            response.final_url = url;
            started = now;
        }
        if (now < started) { finish_error(-5); return; }
        if (now - started >= BROWSER_HTTP_MAX_ATTEMPT_MS)
        {
            finish_error(FETCH_TIMEOUT);
            return;
        }
        body_started = false;
        hop_started = now;
        headers_collected = false;
        checked_download = streaming = false;
        have_info = false;
        last_info = BrowserHttpInfo();
        last_wire_bytes = 0;
        last_progress_ms = now;
        const auto cookie = cookie_jar.header(url, options.cookie_site.empty() ? original_url : options.cookie_site,
                                              options.top_level_navigation, browser_http_unix_seconds(),
                                              redirected_cross_site);
        cookie_sensitive = cookie_sensitive || !cookie.empty();
        cookie_start_generation = browser_cookie_generation();
        char range[64];
        if (resume.total)
        {
            resume.verified = false;
            resume.begin = resume.prefix.size();
            const auto remaining = resume.total - resume.begin;
            resume.end = resume.begin + (remaining < RANGE_BYTES ? remaining : RANGE_BYTES);
            std::snprintf(range, sizeof(range), "bytes=%llu-%llu",
                          static_cast<unsigned long long>(resume.begin),
                          static_cast<unsigned long long>(resume.end - 1));
        }
        // The SDK checks Content-Length before handing us the headers. Allow
        // a file-sized response here and enforce the page limit below once
        // the final response has been classified, before buffering its body.
        const auto timeout = download ? BROWSER_HTTP_DOWNLOAD_MS : BROWSER_HTTP_MAX_ATTEMPT_MS;
        const auto error = browser_http_start_with_cookie(url.c_str(), download ? 0xffffffffULL : options.max_response_bytes,
                                             static_cast<unsigned int>(timeout - (now - started)),
                                             authorized ? ca_file : nullptr, cookie.c_str(), &request.handle,
                                             resume.total ? range : nullptr, resume.total ? resume.etag.c_str() : nullptr);
        if (error < 0) { finish_error(error); return; }
        phase = Phase::Read;
        observe_progress();
    }

    void continue_request()
    {
        request.close();
        continuing_request = true;
        phase = Phase::Start;
    }

    bool check_range_headers()
    {
        if (!resume.total || resume.verified) return true;
        BrowserHttpInfo info {};
        if (browser_http_info(request.handle, &info) < 0) { finish_error(-71); return false; }
        if (!(info.events & BROWSER_HTTP_HEADERS_READY)) return true;
        if (info.status_code == 200)
        {
            // If-Range did not match or the server ignored Range. The current
            // response is a whole representation; discard the old prefix.
            resume = {};
            resume_disabled = true;
            return true;
        }
        const std::string expected = "bytes " + std::to_string(resume.begin) + "-" +
                                     std::to_string(resume.end - 1) + "/" + std::to_string(resume.total);
        std::string range, etag, encoding;
        if (info.status_code == 206 && (info.flags & BROWSER_HTTP_LENGTH_KNOWN) &&
            info.content_length == resume.end - resume.begin &&
            !read_header(request.handle, "Content-Range", range) && range == expected &&
            !read_header(request.handle, "ETag", etag) && etag == resume.etag &&
            !read_header(request.handle, "Content-Encoding", encoding) &&
            (encoding.empty() || lower_copy(encoding) == "identity"))
        {
            resume.verified = true;
            return true;
        }
        // A changed validator, wrong offset, or refusal cannot be spliced in.
        // Send an ordinary GET on this hop without carrying Range to a redirect.
        record_info(info);
        continue_request();
        resume = {};
        resume_disabled = true;
        return false;
    }

    void collect_cookie_headers()
    {
        if (headers_collected || !request.handle) return;
        // Header queries return EINPROGRESS until a complete, valid final
        // header section exists. Cookies survive later body errors/cancellation.
        for (unsigned int index = 0; index < 64; ++index)
        {
            std::string header;
            const auto error = read_header_at(request.handle, "Set-Cookie", index, header);
            if (error == -2) { headers_collected = true; break; }
            if (error == FETCH_TOO_LARGE) continue; // Ignore oversized individual cookie fields.
            if (error < 0) return;
            cookie_sensitive = cookie_jar.store(url, header, browser_http_unix_seconds(),
                options.cookie_site.empty() ? original_url : options.cookie_site,
                options.top_level_navigation, redirected_cross_site) || cookie_sensitive;
        }
        headers_collected = true;
    }

    bool check_download()
    {
        if (!download || checked_download) return true;
        checked_download = true;
        BrowserHttpInfo info {};
        if (browser_http_info(request.handle, &info) < 0 ||
            (!(info.events & BROWSER_HTTP_HEADERS_READY) && info.state != HTTP_FAILED))
        {
            finish_error(-71);
            return false;
        }
        record_info(info);
        const auto status = info.status_code;
        const auto length = (info.flags & BROWSER_HTTP_LENGTH_KNOWN) ? info.content_length : 0;
        std::string type, header, encoding;
        auto error = read_header(request.handle, "Content-Type", type);
        if (!error) error = read_header(request.handle, "Content-Disposition", header);
        if (!error) error = read_header(request.handle, "Content-Encoding", encoding);
        if (error < 0) { finish_error(error); return false; }
        parse_content_type(type, response);
        const auto disposition = browser_download::disposition(header);
        const bool file = download->forced || disposition.attachment ||
                          browser_download::file_type(response.content_type, url);
        if (file && status >= 200 && status < 300 && status != 204 && status != 205)
        {
            download->selected = true;
            // Read may have delivered a short prefix and discovered a framing
            // error in the same call. Never offer to save a known-bad file.
            if (info.state == HTTP_FAILED || status == 206)
            {
                finish_error(info.result < 0 ? info.result : -71);
                return false;
            }
            const auto coding = lower_copy(trim_copy(encoding));
            streaming = coding.empty() || coding == "identity";
            if (!streaming && coding != "gzip" && coding != "x-gzip")
            {
                finish_error(-95);
                return false;
            }
        }
        if (!streaming && length > options.max_response_bytes)
        {
            finish_error(FETCH_TOO_LARGE);
            return false;
        }
        if (download->selected)
        {
            if (!download->begin(disposition.name, url, streaming ? length : 0))
            {
                finish_error(download->file_error ? -download->file_error : FETCH_CANCELLED);
                return false;
            }
            last_progress_ms = browser_http_now_ms();
        }
        return true;
    }

    void collect(long long error)
    {
        BrowserHttpInfo info {};
        const auto queried = browser_http_info(request.handle, &info);
        if (queried < 0) { finish_error(queried); return; }
        record_info(info);
        if (info.state == HTTP_FAILED && info.result < 0) error = info.result;
        if (error < 0)
        {
            if (error == FETCH_ACCESS && info.tls_failure == TLS_FAILURE_TRUST && !authorized)
            {
                request.close();
                if (!keep_running(options)) { finish_error(FETCH_CANCELLED); return; }
                error = browser_http_authorize_ca(ca_file, sizeof(ca_file));
                if (error < 0) { finish_error(error, TLS_FAILURE_TRUST); return; }
                authorized = true;
                response.body.clear();
                start(false);
                return;
            }
            finish_error(error, info.tls_failure);
            return;
        }
        if (info.state != HTTP_COMPLETE) { finish_error(-71); return; }
        if (streaming)
        {
            if ((info.flags & BROWSER_HTTP_LENGTH_KNOWN) && download->bytes != info.content_length)
            {
                finish_error(-71);
                return;
            }
            if (!download->finish()) { finish_error(-download->file_error); return; }
            finish_success();
            return;
        }
        if (resume.total)
        {
            if (!resume.verified || resume.prefix.size() != resume.end) { finish_error(-71); return; }
            if (resume.end < resume.total)
            {
                continue_request();
                return;
            }
            response.body.swap(resume.prefix);
            parse_content_type(resume.content_type, response);
            response.status_code = 200;
            // Responses combined across connections can carry different cache
            // headers. Keep this assembled copy for the current page only.
            response.cache_control = "no-store";
            resume = {};
            finish_success();
            return;
        }
        const auto status = info.status_code;
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)
        {
            std::string location;
            error = read_header(request.handle, "Location", location);
            if (error < 0) { finish_error(error); return; }
            if (!location.empty())
            {
                if (redirects >= 8) { finish_error(-40); return; }
                std::string next;
                if (!normalize_url(browser_resolve_url(url, location), next)) { finish_error(-22); return; }
                if (browser_cookies::Url(url).secure && !browser_cookies::Url(next).secure)
                { finish_error(FETCH_ACCESS); return; }
                redirected_cross_site = redirected_cross_site || !browser_cookies::same_site(url, next);
                url = std::move(next);
                ++redirects;
                request.close();
                response = BrowserFetchResult();
                response.attempts = attempts;
                response.final_url = url;
                continuing_request = true;
                phase = Phase::Start;
                return;
            }
        }
        std::string content_type, encoding, age, vary;
        error = read_header(request.handle, "Content-Type", content_type);
        if (!error) error = read_header(request.handle, "Content-Encoding", encoding);
        if (!error) error = read_header(request.handle, "Cache-Control", response.cache_control);
        if (!error) error = read_header(request.handle, "Age", age);
        if (!error) error = read_header(request.handle, "Vary", vary);
        if (error < 0) { finish_error(error); return; }
        response.cache_vary_star = vary.find('*') != std::string::npos;
        for (char ch : trim_copy(age))
        {
            if (ch < '0' || ch > '9') { response.cache_age = 3600; break; }
            const unsigned int value = response.cache_age * 10 + static_cast<unsigned int>(ch - '0');
            response.cache_age = value > 3600 ? 3600 : value;
        }
        std::string decoding_error;
        if (!browser_decode_content(response.body, encoding, options.max_response_bytes, decoding_error))
        {
            finish_error(-95);
            response.error = response.error_summary = "HTTP content decoding failed: " + decoding_error;
            return;
        }
        parse_content_type(content_type, response);
        // The bridge requests identity. If a server sends gzip anyway, use
        // the same bounded, checksum-verified decoder as ordinary pages.
        if (download && download->selected)
        {
            download->total = response.body.size();
            for (std::size_t offset = 0; offset < response.body.size(); offset += 32768)
            {
                if (!keep_running(options)) { cancel(); return; }
                const auto size = std::min<std::size_t>(32768, response.body.size() - offset);
                if (!download->append(response.body.data() + offset, size))
                {
                    finish_error(-download->file_error);
                    return;
                }
            }
            if (!download->finish()) { finish_error(-download->file_error); return; }
            response.body.clear();
            finish_success();
            return;
        }
        // The page cache is URL-based. Do not share cookie-dependent responses
        // between sessions or reuse them after a later Set-Cookie update.
        if (cookie_sensitive || cookie_start_generation != browser_cookie_generation() ||
            lower_copy(vary).find("cookie") != std::string::npos)
            response.cache_control += ", no-store";
        finish_success();
    }

    void finish_success()
    {
        response.ok = true;
        request.close();
        phase = Phase::Done;
    }

    bool poll(bool allow_start)
    {
        if (phase == Phase::Done) return true;
        if (!keep_running(options)) { cancel(); return true; }
        const auto now = browser_http_now_ms();
        if (now == ~0ULL) { finish_error(-5); return phase == Phase::Done; }
        if (phase == Phase::Backoff)
        {
            if (now < retry_at)
            {
                const unsigned int remaining = static_cast<unsigned int>(retry_at - now);
                const unsigned int seconds = (remaining + 999) / 1000;
                if (seconds != displayed_seconds)
                {
                    displayed_seconds = seconds;
                    notify(BrowserRetryStatus::Phase::Waiting, remaining);
                }
                return false;
            }
            if (!allow_start) return false;
            notify(BrowserRetryStatus::Phase::Starting, 0);
            phase = Phase::Start;
            if (!keep_running(options)) { cancel(); return true; }
        }
        if (phase == Phase::Start)
        {
            if (!allow_start) return false;
            const bool new_attempt = !continuing_request;
            continuing_request = false;
            start(new_attempt);
            if (phase != Phase::Read) return phase == Phase::Done;
        }
        else
        {
            // Keep one total budget across redirects and trust-file retries.
            // Each response gets a header wait, then an idle limit for the body.
            if (now < hop_started || now < last_progress_ms)
            {
                finish_error(-5);
                return phase == Phase::Done;
            }
            const auto timeout = download && download->selected ? BROWSER_HTTP_DOWNLOAD_MS : BROWSER_HTTP_MAX_ATTEMPT_MS;
            const bool total_expired = now - started >= timeout;
            const bool headers_expired = !body_started && now - hop_started >= RESPONSE_HEADERS_MS;
            const bool body_idle = body_started && last_info.state != HTTP_COMPLETE &&
                                   now - last_progress_ms >= RESPONSE_BODY_IDLE_MS;
            if (total_expired || headers_expired || body_idle)
            {
                finish_error(FETCH_TIMEOUT, 0, body_idle && !total_expired);
                return phase == Phase::Done;
            }
        }
        // Bound work per turn. A positive Read can expose more buffered data,
        // but must not starve another request, navigation or the first paint.
        char buffer[8192];
        for (unsigned int reads = 0; reads < 4 && phase == Phase::Read; ++reads)
        {
            if (!keep_running(options)) { cancel(); return true; }
            const auto count = browser_http_read(request.handle, buffer, sizeof(buffer));
            collect_cookie_headers();
            if (!check_range_headers()) break;
            if (count >= 0 && !check_download()) break;
            if (count > 0 && streaming)
            {
                if (static_cast<unsigned long long>(count) > sizeof(buffer)) { finish_error(-71); break; }
                if (!download->append(buffer, static_cast<std::size_t>(count)))
                {
                    finish_error(-download->file_error);
                    break;
                }
            }
            else if (count > 0)
            {
                auto &body = resume.total ? resume.prefix : response.body;
                const auto limit = resume.total ? resume.end : options.max_response_bytes;
                if (static_cast<unsigned long long>(count) > sizeof(buffer) ||
                    (resume.total && !resume.verified) || body.size() > limit ||
                    static_cast<unsigned long long>(count) > limit - body.size())
                {
                    browser_http_cancel(request.handle);
                    finish_error(FETCH_TOO_LARGE);
                    break;
                }
                body.append(buffer, static_cast<std::size_t>(count));
            }
            else if (count == FETCH_AGAIN) break;
            else { collect(count); break; }
            const auto current = browser_http_now_ms();
            if (current == ~0ULL || current < now) { finish_error(-5); break; }
            if (current - now >= 8) break;
        }
        if (phase == Phase::Read) observe_progress();
        return phase == Phase::Done;
    }

    void cancel()
    {
        if (phase == Phase::Done) return;
        if (request.handle) browser_http_cancel(request.handle);
        if (download) download->discard();
        request.close();
        resume = {};
        fail(response, FETCH_CANCELLED);
        phase = Phase::Done;
    }
};

BrowserFetchTask::BrowserFetchTask(const std::string &url, const BrowserFetchOptions &options)
    : impl_(new Impl(url, options)) {}

BrowserFetchTask::~BrowserFetchTask() = default;

bool BrowserFetchTask::poll(bool allow_start)
{
    try { return impl_->poll(allow_start); }
    catch (const std::bad_alloc &)
    {
        if (impl_->request.handle) browser_http_cancel(impl_->request.handle);
        impl_->finish_error(-12);
        return true;
    }
}

bool BrowserFetchTask::active() const { return impl_->request.handle != 0; }

bool BrowserFetchTask::done() const { return impl_->phase == Impl::Phase::Done; }

void BrowserFetchTask::cancel() { impl_->cancel(); }

const BrowserFetchResult &BrowserFetchTask::result() const { return impl_->response; }

BrowserFetchResult BrowserFetchTask::take_result()
{
    if (!done()) cancel();
    return std::move(impl_->response);
}

BrowserFetchResult browser_fetch_url(const std::string &url, const BrowserFetchOptions &options)
{
    try
    {
        BrowserFetchTask task(url, options);
        while (!task.poll()) browser_http_pause();
        return task.take_result();
    }
    catch (const std::bad_alloc &)
    {
        BrowserFetchResult result;
        fail(result, -12);
        return result;
    }
}
