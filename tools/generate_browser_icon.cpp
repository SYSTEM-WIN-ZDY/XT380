// Original browser icon, rendered with the browser's own first-party geometry.
// Host only:
//   g++ -std=c++17 -O2 tools/generate_browser_icon.cpp -o /tmp/browser-icon
//   /tmp/browser-icon graphics/icon/browser.png
#include "../user/browser/browser_ui.h"
#include <fstream>
#include <iostream>

namespace
{
using Bytes = std::vector<unsigned char>;

void append32(Bytes &bytes, uint32_t value)
{
    for (int shift = 24; shift >= 0; shift -= 8) bytes.push_back(static_cast<unsigned char>(value >> shift));
}

void chunk(Bytes &png, const char *kind, const Bytes &body)
{
    append32(png, static_cast<uint32_t>(body.size()));
    const size_t first = png.size();
    png.insert(png.end(), kind, kind + 4);
    png.insert(png.end(), body.begin(), body.end());
    uint32_t crc = 0xffffffff;
    for (size_t i = first; i < png.size(); ++i)
    {
        crc ^= png[i];
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
    }
    append32(png, ~crc);
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 2)
    {
        std::cerr << "Usage: browser-icon OUTPUT.png\n";
        return 2;
    }
    browser_ui::Canvas canvas;
    canvas.begin({0, 0, 64, 64}, 0x255fdbff);
    canvas.icon(browser_ui::Icon::Globe, {0, 0, 64, 64}, 0xffffffff, 48);
    Bytes rows;
    for (int y = 0; y < 64; ++y)
    {
        rows.push_back(0); // PNG filter: none.
        for (int x = 0; x < 64; ++x)
        {
            const auto p = canvas.pixels()[y * 64 + x];
            const float dx = std::max(std::abs(x + .5f - 32) - 14, 0.0f);
            const float dy = std::max(std::abs(y + .5f - 32) - 14, 0.0f);
            const float coverage = std::clamp(16.5f - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f);
            rows.insert(rows.end(), {p.Red, p.Green, p.Blue, static_cast<unsigned char>(coverage * 255)});
        }
    }
    // One stored DEFLATE block is enough for this 64x64 RGBA resource.
    const uint16_t length = static_cast<uint16_t>(rows.size());
    Bytes stream {0x78, 0x01, 0x01, static_cast<unsigned char>(length), static_cast<unsigned char>(length >> 8),
                  static_cast<unsigned char>(~length), static_cast<unsigned char>((~length) >> 8)};
    stream.insert(stream.end(), rows.begin(), rows.end());
    uint32_t a = 1, b = 0;
    for (auto byte : rows) { a = (a + byte) % 65521; b = (b + a) % 65521; }
    append32(stream, (b << 16) | a);
    Bytes png {137, 80, 78, 71, 13, 10, 26, 10};
    Bytes header;
    append32(header, 64); append32(header, 64);
    header.insert(header.end(), {8, 6, 0, 0, 0});
    chunk(png, "IHDR", header); chunk(png, "IDAT", stream); chunk(png, "IEND", {});
    std::ofstream output(argv[1], std::ios::binary);
    output.write(reinterpret_cast<const char *>(png.data()), png.size());
    return output.good() ? 0 : 1;
}
