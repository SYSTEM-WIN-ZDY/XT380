#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include "../frameworks/StardustUI/includes/text/text_renderer.hpp"
#include "../frameworks/StardustUI/includes/text/font.hpp"
#include "../frameworks/StardustUI/includes/text/truetype/face.hpp"

namespace stardustui
{
bool file_exists_platform(const char *path) { return std::ifstream(path).good(); }
bool file_remove_platform(const char *) { return false; }
bool file_write_bytes_platform(const char *, const File::byte *, int) { return false; }
bool file_append_text_platform(const char *, const char *, int) { return false; }
bool file_read_bytes_platform(const char *path, File::byte *&bytes, int &size)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::vector<char> data((std::istreambuf_iterator<char>(input)), {});
    size = (int)data.size();
    bytes = new File::byte[size];
    if (size) std::memcpy(bytes, data.data(), size);
    return true;
}
}

using stardustui::text::TextBitmap;
static int max_int(int first, int second) { return first > second ? first : second; }
#include <textbox_line_height.inc>

static TextBitmap draw(const char *text, unsigned size)
{
    TextBitmap bitmap;
    assert(stardustui::text::rasterize_text(text, 0xffffffff, size, bitmap));
    assert(bitmap.width > 0 && bitmap.height > 0);
    assert(bitmap.pixels.size() == bitmap.width * bitmap.height);
    return bitmap;
}

static unsigned coverage(const TextBitmap &bitmap, int x, int y)
{
    x -= bitmap.origin_x;
    y -= bitmap.origin_y;
    if (x < 0 || y < 0 || x >= bitmap.width || y >= bitmap.height) return 0;
    return bitmap.pixels[y * bitmap.width + x] & 255;
}

static void measure(const char *text, unsigned size, unsigned &width, unsigned &height)
{
    assert(stardustui::text::measure_text(text, size, width, height));
}

static void split_run(const char *first, const char *second, unsigned size)
{
    TextBitmap left = draw(first, size), right = draw(second, size);
    std::string joined = std::string(first) + second;
    TextBitmap full = draw(joined.c_str(), size);
    unsigned advance, height, second_advance, second_height, total, total_height;
    measure(first, size, advance, height);
    measure(second, size, second_advance, second_height);
    measure(joined.c_str(), size, total, total_height);
    assert(total == advance + second_advance && height == second_height && height == total_height);
    int x1 = std::min({left.origin_x, right.origin_x + (int)advance, full.origin_x});
    int x2 = std::max({left.origin_x + left.width, right.origin_x + (int)advance + right.width,
                       full.origin_x + full.width});
    int y1 = std::min({left.origin_y, right.origin_y, full.origin_y});
    int y2 = std::max({left.origin_y + left.height, right.origin_y + right.height, full.origin_y + full.height});
    for (int y = y1; y < y2; ++y)
        for (int x = x1; x < x2; ++x)
        {
            unsigned next = coverage(right, x - (int)advance, y);
            unsigned expected = next ? next : coverage(left, x, y);
            assert(coverage(full, x, y) == expected);
        }
}

static void textbox_rows(const stardustui::text::TrueTypeFace &face, unsigned size)
{
    const double scale = (double)size / face.units_per_em();
    const int ascent = (int)std::ceil(face.ascender() * scale);
    const int descent = (int)std::ceil(-face.descender() * scale);
    const int font_height = std::max(ascent + descent, (int)std::ceil(face.line_height() * scale));
    const int row_step = textbox_line_height(size);
    assert(row_step >= font_height);
    TextBitmap row = draw("ÁÉÅgjpqyAQ中文", size);
    TextBitmap next = draw("中文Ágjpq", size);
    // The second row paints an opaque background over its entire bitmap. None
    // of the first row's ink may lie in that rectangle, even above/below H田.
    for (int y = 0; y < row.height; ++y)
        for (int x = 0; x < row.width; ++x)
            if (row.pixels[y * row.width + x] & 255)
            {
                int px = x + row.origin_x, py = y + row.origin_y;
                bool overwritten = px >= next.origin_x && px < next.origin_x + next.width &&
                                   py >= row_step + next.origin_y && py < row_step + next.origin_y + next.height;
                if (overwritten)
                    std::fprintf(stderr, "textbox row overlap size=%u row=%d font_height=%d ink_y=%d origin_y=%d\n",
                                 size, row_step, font_height, py, row.origin_y);
                assert(!overwritten);
            }
}

static unsigned long long fingerprint(const TextBitmap &bitmap)
{
    unsigned long long hash = 1469598103934665603ULL;
    for (int i = 0; i < bitmap.pixels.size(); ++i) hash = (hash ^ bitmap.pixels[i]) * 1099511628211ULL;
    return hash ^ (unsigned)bitmap.width ^ ((unsigned long long)(unsigned)bitmap.height << 32);
}

int main(int argc, char **argv)
{
    assert(argc >= 4);
    unsigned samples = 0;
    for (int font = 1; font < argc - 1; ++font)
    {
        assert(Font::set_default_font_path(argv[font]));
        stardustui::text::TrueTypeFace face;
        assert(face.load(argv[font]));
        const char *reference_text = face.glyph_index_from_codepoint(0x7530) ? "H田" : "H";
        for (unsigned size : {8U, 10U, 16U, 24U, 36U, 64U})
        {
            textbox_rows(face, size);
            unsigned reference_width, reference_height;
            measure(reference_text, size, reference_width, reference_height);
            TextBitmap reference = draw(reference_text, size);
            int top = 100000;
            for (int y = 0; y < reference.height; ++y)
                for (int x = 0; x < reference.width; ++x)
                    if (reference.pixels[y * reference.width + x] & 255)
                        top = std::min(top, y + reference.origin_y);
            assert(top == 0);
            for (const char *text : {"H", "a", "g", "Áj", "田", "中文Agj"})
            {
                unsigned width, height;
                measure(text, size, width, height);
                assert(height == reference_height);
                ++samples;
            }
            split_run("H", "a", size);
            split_run("a", "gj", size);
            split_run("中文", "Agj", size);
            split_run("H", "Áj", size);
            unsigned multi_width, multi_height;
            measure("a\ng", size, multi_width, multi_height);
            assert(multi_height > reference_height);
        }
    }
    // A repeated path must reload even when the old and new pathname are equal.
    auto copy = [](const char *source, const char *destination) {
        std::ifstream input(source, std::ios::binary);
        std::ofstream output(destination, std::ios::binary | std::ios::trunc);
        output << input.rdbuf();
        assert(output.good());
    };
    copy(argv[1], argv[argc - 1]);
    assert(Font::set_default_font_path(argv[argc - 1]));
    unsigned generation = Font::default_font_generation();
    auto before = fingerprint(draw("H田Agj", 36));
    copy(argv[2], argv[argc - 1]);
    assert(Font::set_default_font_path(argv[argc - 1]));
    assert(Font::default_font_generation() != generation);
    auto after = fingerprint(draw("H田Agj", 36));
    assert(before != after);
    stardustui::File::byte *bytes = nullptr;
    int size = 0;
    assert(stardustui::File::read_bytes(argv[1], bytes, size));
    assert(Font::set_default_font_memory(bytes, size));
    stardustui::File::free_bytes(bytes);
    assert(fingerprint(draw("H田Agj", 36)) == before);
    Font::clear_default_font();
    std::printf("stardust_reference_samples=%u split_runs=passed overhangs=preserved textbox_rows=passed font_reload=passed\n", samples);
}
