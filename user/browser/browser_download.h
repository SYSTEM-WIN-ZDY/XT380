#pragma once

#include "../xapi/include/ime_utf8.h"
#include <cerrno>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace browser_download
{

inline std::string token(std::string text)
{
    const auto start = text.find_first_not_of(" \t");
    if (start == std::string::npos) return {};
    text = text.substr(start, text.find_last_not_of(" \t") - start + 1);
    for (auto &ch : text)
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    return text;
}

inline std::string unescape(const std::string &text)
{
    auto hex = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] != '%') out += text[i];
        else
        {
            if (i + 2 >= text.size()) return {};
            int high = hex(text[i + 1]), low = hex(text[i + 2]);
            if (high < 0 || low < 0) return {};
            out += static_cast<char>(high * 16 + low);
            i += 2;
        }
    }
    return out;
}

// Treat every source of a suggested name as untrusted, including HTML and
// percent-decoded URL segments. Leave room for a collision suffix on FAT.
inline std::string filename(std::string value)
{
    value.erase(0, value.find_last_of("/\\") + 1);
    value.erase(0, value.find_first_not_of(" ."));
    std::string name;
    for (std::size_t i = 0; i < value.size();)
    {
        const auto n = ime_utf8_scalar_bytes(value.data() + i, value.size() - i);
        if (!n) return {};
        const unsigned char ch = value[i];
        if (ch < 32 || ch == 127 || std::string_view("<>:\"|?*").find(ch) != std::string_view::npos)
            name += '_';
        else if (n == 3 && ch == 0xe2 && ((static_cast<unsigned char>(value[i + 1]) == 0x80 &&
                 static_cast<unsigned char>(value[i + 2]) >= 0xaa && static_cast<unsigned char>(value[i + 2]) <= 0xae) ||
                 (static_cast<unsigned char>(value[i + 1]) == 0x81 &&
                 static_cast<unsigned char>(value[i + 2]) >= 0xa6 && static_cast<unsigned char>(value[i + 2]) <= 0xa9)))
            name += '_'; // Directional overrides can disguise a file extension.
        else
            name.append(value, i, n);
        i += n;
        if (name.size() >= 156) break;
    }
    name.erase(name.find_last_not_of(" .") + 1);
    return name;
}

struct Disposition
{
    bool attachment = false;
    std::string name;
};

inline Disposition disposition(const std::string &header)
{
    auto pos = header.find(';');
    Disposition result {token(header.substr(0, pos)) == "attachment", {}};
    while (pos != std::string::npos && pos < header.size())
    {
        const auto begin = ++pos;
        pos = header.find_first_of(";=", begin);
        if (pos == std::string::npos || header[pos] != '=') continue;
        const auto key = token(header.substr(begin, pos - begin));
        pos = header.find_first_not_of(" \t", pos + 1);
        if (pos == std::string::npos) break;
        std::string value;
        if (header[pos] == '"')
        {
            ++pos;
            while (pos < header.size() && header[pos] != '"')
            {
                if (header[pos] == '\\' && pos + 1 < header.size() &&
                    (header[pos + 1] == '"' || header[pos + 1] == '\\')) ++pos;
                value += header[pos++];
            }
            if (pos == header.size()) break;
            pos = header.find(';', pos + 1);
        }
        else
        {
            const auto start = pos;
            pos = header.find(';', start);
            value = header.substr(start, pos - start);
            value.erase(value.find_last_not_of(" \t") + 1);
        }
        if (key == "filename" && result.name.empty()) result.name = filename(value);
        if (key == "filename*")
        {
            const auto quote = value.find('\'');
            if (quote == std::string::npos || token(value.substr(0, quote)) != "utf-8") continue;
            const auto language = value.find('\'', quote + 1);
            if (language == std::string::npos) continue;
            auto decoded = filename(unescape(value.substr(language + 1)));
            if (!decoded.empty()) return {result.attachment, decoded};
        }
    }
    return result;
}

inline std::string url_filename(const std::string &url)
{
    const auto scheme = url.find("://");
    if (scheme == std::string::npos) return {};
    const auto end = url.find_first_of("?#", scheme + 3);
    const auto slash = url.rfind('/', end);
    if (slash == std::string::npos || slash < scheme + 3) return {};
    return filename(unescape(url.substr(slash + 1, end - slash - 1)));
}

inline bool file_type(const std::string &type, const std::string &url)
{
    if (type.empty() || type == "text/plain")
    {
        const auto name = token(url_filename(url));
        const auto dot = name.rfind('.');
        if (dot == std::string::npos) return false;
        const auto ext = name.substr(dot);
        for (const char *suffix : {".zip", ".7z", ".rar", ".tar", ".gz", ".xz", ".pdf", ".bin", ".iso",
                                   ".elf", ".exe", ".docx", ".xlsx", ".pptx", ".apk", ".deb", ".xbps"})
            if (ext == suffix) return true;
        return false;
    }
    if (type == "application/xhtml+xml" || type == "application/xml" || type == "application/json" ||
        type == "application/javascript" || type == "application/ecmascript" ||
        (type.size() > 5 && type.compare(type.size() - 5, 5, "+json") == 0)) return false;
    return type.rfind("application/", 0) == 0 || type.rfind("audio/", 0) == 0 || type.rfind("video/", 0) == 0 ||
           type.rfind("image/", 0) == 0 || type.rfind("font/", 0) == 0 || type == "binary/octet-stream";
}

} // namespace browser_download

// Owned by one top-level navigation. Subresource and script fetches never
// receive a writer. Only a confirmed, exclusively created file can be removed.
struct BrowserDownload
{
    BrowserDownload() = default;
    BrowserDownload(const BrowserDownload &) = delete;
    BrowserDownload &operator=(const BrowserDownload &) = delete;
    ~BrowserDownload() { discard(); }

    std::string directory, suggested, path;
    bool forced = false, selected = false, cleanup_failed = false;
    unsigned long long bytes = 0, total = 0;
    int file_error = 0;
    bool (*confirm)(const std::string &name, unsigned long long total, void *context) = nullptr;
    void (*progress)(const BrowserDownload &, void *context) = nullptr;
    void *context = nullptr;

    bool begin(std::string name, const std::string &url, unsigned long long size)
    {
        selected = true;
        total = size;
        if (name.empty()) name = browser_download::filename(suggested);
        if (name.empty()) name = browser_download::url_filename(url);
        if (name.empty()) name = "download.bin";
        if (!confirm || !confirm(name, total, context)) return false;
        if (directory.empty()) return failed(ENOENT);
        struct stat info {};
        if (lstat(directory.c_str(), &info) < 0)
        {
            if (errno != ENOENT) return failed(errno);
            if (mkdir(directory.c_str(), 0700) < 0 && errno != EEXIST) return failed(errno);
            if (lstat(directory.c_str(), &info) < 0) return failed(errno);
        }
        if (!S_ISDIR(info.st_mode)) return failed(ENOTDIR);

        const auto dot = name.rfind('.');
        const auto stem = name.substr(0, dot);
        const auto extension = dot == std::string::npos ? std::string() : name.substr(dot);
        for (unsigned i = 0; i < 1000; ++i)
        {
            const auto suffix = i ? " (" + std::to_string(i) + ")" : std::string();
            path = directory + "/" + stem + suffix + extension;
            fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0)
            {
                if (progress) progress(*this, context);
                return true;
            }
            if (errno != EEXIST) return failed(errno);
        }
        return failed(EEXIST);
    }

    bool append(const char *data, std::size_t size)
    {
        while (size)
        {
            const auto count = write(fd, data, size);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return failed(count < 0 ? errno : EIO);
            data += count;
            size -= count;
            bytes += count;
        }
        if (progress) progress(*this, context);
        return true;
    }

    bool finish()
    {
        if (fsync(fd) < 0) return failed(errno);
        const int result = close(fd);
        fd = -1;
        if (result < 0)
        {
            file_error = errno;
            cleanup_failed = unlink(path.c_str()) < 0 && errno != ENOENT;
            return false;
        }
        return true;
    }

    void discard()
    {
        if (fd < 0) return;
        close(fd);
        fd = -1;
        cleanup_failed = unlink(path.c_str()) < 0 && errno != ENOENT;
    }

private:
    int fd = -1;

    bool failed(int code)
    {
        file_error = code;
        discard();
        return false;
    }
};
