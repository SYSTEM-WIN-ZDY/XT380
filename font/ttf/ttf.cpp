#include <graphics/accel2d.h>
#define STB_TRUETYPE_IMPLEMENTATION
#include "./stb_ttf.h"
#undef STB_TRUETYPE_IMPLEMENTATION
#include "krlibc.h"
#include "stdarg.h"
#include "stdint.h"
#include <fs/vfs/vfs.h>
#include <graphics/GOP.hpp>
#include <graphics/sheet.h>
#include <math.hpp>
#include <proto.hpp>
#include <ttf.h>
#include "font_file.h"
#include "font_catalog.h"
#include <errno.h>

// Reuse the SHA-256 implementation already linked by the kernel authentication service.
extern "C" int mbedtls_sha256(const unsigned char *input, size_t length, unsigned char output[32], int is224);

char          *ttf_buffer;
stbtt_fontinfo font;

extern char          *ttf_buffer_c;
extern stbtt_fontinfo font_c;

extern char          *ttf_buffer_m;
extern stbtt_fontinfo font_m;

static uint16_t ttf_u16(const uint8_t *data)
{
    return (uint16_t)((data[0] << 8) | data[1]);
}

static int16_t ttf_s16(const uint8_t *data)
{
    return (int16_t)ttf_u16(data);
}

static uint32_t ttf_u32(const uint8_t *data)
{
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) | ((uint32_t)data[2] << 8) | data[3];
}

typedef struct TTFTable
{
    uint32_t offset;
    uint32_t length;
} TTFTable;

static bool ttf_range_fits(size_t size, size_t offset, size_t length)
{
    return offset <= size && length <= size - offset;
}

static bool ttf_find_table(const uint8_t *data, size_t size, uint32_t font_offset, const char tag[4], TTFTable *table)
{
    if (!ttf_range_fits(size, font_offset, 12)) { return false; }

    uint16_t num_tables = ttf_u16(data + font_offset + 4);
    if (num_tables == 0 || num_tables > 128 || !ttf_range_fits(size, font_offset + 12, (size_t)num_tables * 16)) {
        return false;
    }

    for (uint16_t i = 0; i < num_tables; ++i) {
        const uint8_t *entry = data + font_offset + 12 + (size_t)i * 16;
        if (entry[0] == (uint8_t)tag[0] && entry[1] == (uint8_t)tag[1] && entry[2] == (uint8_t)tag[2] &&
            entry[3] == (uint8_t)tag[3]) {
            table->offset = ttf_u32(entry + 8);
            table->length = ttf_u32(entry + 12);
            return ttf_range_fits(size, table->offset, table->length);
        }
    }

    return false;
}

static bool ttf_validate_cmap_subtable(const uint8_t *table, uint32_t table_size, uint32_t offset)
{
    if (!ttf_range_fits(table_size, offset, 2)) { return false; }

    uint16_t format = ttf_u16(table + offset);
    if (format == 0) {
        if (!ttf_range_fits(table_size, offset, 6)) { return false; }
        uint16_t length = ttf_u16(table + offset + 2);
        return length >= 262 && ttf_range_fits(table_size, offset, length);
    }

    if (format == 4) {
        if (!ttf_range_fits(table_size, offset, 16)) { return false; }
        uint16_t length = ttf_u16(table + offset + 2);
        if (length < 16 || !ttf_range_fits(table_size, offset, length)) { return false; }

        uint16_t seg_count = ttf_u16(table + offset + 6) / 2;
        if (seg_count == 0 || length < 16 + (uint32_t)seg_count * 8) { return false; }

        const uint8_t *subtable = table + offset;
        for (uint16_t i = 0; i < seg_count; ++i) {
            uint16_t end    = ttf_u16(subtable + 14 + (uint32_t)i * 2);
            uint16_t start  = ttf_u16(subtable + 14 + (uint32_t)seg_count * 2 + 2 + (uint32_t)i * 2);
            uint16_t range_offset =
                ttf_u16(subtable + 14 + (uint32_t)seg_count * 6 + 2 + (uint32_t)i * 2);
            if (start > end) { return false; }
            if (range_offset != 0) {
                uint32_t range_offset_pos = 14 + (uint32_t)seg_count * 6 + 2 + (uint32_t)i * 2;
                uint32_t last_glyph_pos   = range_offset_pos + range_offset + ((uint32_t)end - start) * 2;
                if (!ttf_range_fits(length, last_glyph_pos, 2)) { return false; }
            }
        }
        return true;
    }

    if (format == 6) {
        if (!ttf_range_fits(table_size, offset, 10)) { return false; }
        uint16_t length = ttf_u16(table + offset + 2);
        uint16_t count  = ttf_u16(table + offset + 8);
        return length >= 10 + (uint32_t)count * 2 && ttf_range_fits(table_size, offset, length);
    }

    if (format == 12 || format == 13) {
        if (!ttf_range_fits(table_size, offset, 16)) { return false; }
        uint32_t length  = ttf_u32(table + offset + 4);
        uint32_t ngroups = ttf_u32(table + offset + 12);
        return length >= 16 && ngroups <= (length - 16) / 12 && ttf_range_fits(table_size, offset, length);
    }

    return false;
}

static bool ttf_validate_cmap(const uint8_t *data, const TTFTable *cmap)
{
    if (cmap->length < 4) { return false; }

    const uint8_t *table      = data + cmap->offset;
    uint16_t       num_tables = ttf_u16(table + 2);
    if (num_tables == 0 || cmap->length < 4 + (uint32_t)num_tables * 8) { return false; }

    uint32_t selected_offset = 0;
    bool     selected        = false;
    for (uint16_t i = 0; i < num_tables; ++i) {
        const uint8_t *record   = table + 4 + (uint32_t)i * 8;
        uint16_t       platform = ttf_u16(record);
        uint16_t       encoding = ttf_u16(record + 2);
        uint32_t       offset   = ttf_u32(record + 4);

        if (platform == 3 && (encoding == 1 || encoding == 10)) {
            selected_offset = offset;
            selected        = true;
        } else if (platform == 0) {
            selected_offset = offset;
            selected        = true;
        }
    }

    return selected && ttf_validate_cmap_subtable(table, cmap->length, selected_offset);
}

static bool ttf_validate_glyf(const uint8_t *data, const TTFTable *glyf, const TTFTable *loca, uint16_t num_glyphs,
                              uint16_t loc_format)
{
    uint32_t previous_offset = 0;
    for (uint32_t glyph = 0; glyph < num_glyphs; ++glyph) {
        uint32_t glyph_offset;
        uint32_t next_offset;
        if (loc_format == 0) {
            glyph_offset = (uint32_t)ttf_u16(data + loca->offset + glyph * 2) * 2;
            next_offset  = (uint32_t)ttf_u16(data + loca->offset + (glyph + 1) * 2) * 2;
        } else {
            glyph_offset = ttf_u32(data + loca->offset + glyph * 4);
            next_offset  = ttf_u32(data + loca->offset + (glyph + 1) * 4);
        }

        if (glyph_offset < previous_offset || next_offset < glyph_offset || next_offset > glyf->length) {
            return false;
        }
        previous_offset = glyph_offset;

        uint32_t glyph_size = next_offset - glyph_offset;
        if (glyph_size == 0) { continue; }
        if (glyph_size < 10) { return false; }

        const uint8_t *glyph_data         = data + glyf->offset + glyph_offset;
        int16_t        number_of_contours = ttf_s16(glyph_data);
        if (number_of_contours > 0) {
            uint32_t contours = (uint16_t)number_of_contours;
            uint32_t end_pts  = 10 + contours * 2;
            if (!ttf_range_fits(glyph_size, end_pts, 2)) { return false; }

            uint16_t last_point = ttf_u16(glyph_data + end_pts - 2);
            uint32_t points     = (uint32_t)last_point + 1;
            uint16_t ins_len    = ttf_u16(glyph_data + end_pts);
            uint32_t pos        = end_pts + 2 + ins_len;
            if (!ttf_range_fits(glyph_size, pos, 0)) { return false; }

            uint32_t x_bytes = 0;
            uint32_t y_bytes = 0;
            for (uint32_t i = 0; i < points; ++i) {
                if (!ttf_range_fits(glyph_size, pos, 1)) { return false; }
                uint8_t flags  = glyph_data[pos++];
                uint32_t count = 1;
                if (flags & 8) {
                    if (!ttf_range_fits(glyph_size, pos, 1)) { return false; }
                    count += glyph_data[pos++];
                }
                if (count > points - i) { return false; }
                for (uint32_t j = 0; j < count; ++j) {
                    if (flags & 2) {
                        x_bytes += 1;
                    } else if (!(flags & 16)) {
                        x_bytes += 2;
                    }
                    if (flags & 4) {
                        y_bytes += 1;
                    } else if (!(flags & 32)) {
                        y_bytes += 2;
                    }
                }
                i += count - 1;
            }
            if (!ttf_range_fits(glyph_size, pos, x_bytes) || !ttf_range_fits(glyph_size, pos + x_bytes, y_bytes)) {
                return false;
            }
        } else if (number_of_contours < 0) {
            uint32_t pos        = 10;
            bool     more       = true;
            bool     have_instructions = false;
            uint32_t components = 0;
            while (more) {
                if (++components > 1024 || !ttf_range_fits(glyph_size, pos, 4)) { return false; }
                uint16_t flags           = ttf_u16(glyph_data + pos);
                uint16_t component_glyph = ttf_u16(glyph_data + pos + 2);
                pos += 4;
                if (component_glyph >= num_glyphs) { return false; }
                if (flags & (1 << 8)) { have_instructions = true; }

                pos += (flags & 1) ? 4 : 2;
                if (flags & (1 << 3)) {
                    pos += 2;
                } else if (flags & (1 << 6)) {
                    pos += 4;
                } else if (flags & (1 << 7)) {
                    pos += 8;
                }
                if (!ttf_range_fits(glyph_size, pos, 0)) { return false; }
                more = (flags & (1 << 5)) != 0;
            }
            if (have_instructions) {
                if (!ttf_range_fits(glyph_size, pos, 2)) { return false; }
                uint16_t instructions = ttf_u16(glyph_data + pos);
                if (!ttf_range_fits(glyph_size, pos + 2, instructions)) { return false; }
            }
        }
    }

    return true;
}

static bool ttf_validate_font_data(const uint8_t *data, size_t size, uint32_t *font_offset_out)
{
    if (size < 12) { return false; }

    uint32_t sfnt = ttf_u32(data);
    if (sfnt == 0x4f54544f) {
        write_serial_string("init_ttf: OpenType/CFF fonts are not accepted by the kernel stb path\n");
        return false;
    }
    if (sfnt != 0x00010000 && sfnt != 0x74727565) { return false; }

    uint16_t num_tables = ttf_u16(data + 4);
    if (num_tables == 0 || num_tables > 128 || !ttf_range_fits(size, 12, (size_t)num_tables * 16)) {
        return false;
    }

    for (uint16_t i = 0; i < num_tables; ++i) {
        TTFTable table = {
            .offset = ttf_u32(data + 12 + (size_t)i * 16 + 8),
            .length = ttf_u32(data + 12 + (size_t)i * 16 + 12),
        };
        if (!ttf_range_fits(size, table.offset, table.length)) { return false; }
    }

    TTFTable cmap;
    TTFTable head;
    TTFTable hhea;
    TTFTable hmtx;
    TTFTable maxp;
    TTFTable loca;
    TTFTable glyf;
    if (!ttf_find_table(data, size, 0, "cmap", &cmap) || !ttf_find_table(data, size, 0, "head", &head) ||
        !ttf_find_table(data, size, 0, "hhea", &hhea) || !ttf_find_table(data, size, 0, "hmtx", &hmtx) ||
        !ttf_find_table(data, size, 0, "maxp", &maxp) || !ttf_find_table(data, size, 0, "loca", &loca) ||
        !ttf_find_table(data, size, 0, "glyf", &glyf)) {
        return false;
    }

    if (head.length < 54 || hhea.length < 36 || maxp.length < 6) { return false; }

    uint16_t num_glyphs          = ttf_u16(data + maxp.offset + 4);
    uint16_t num_long_h_metrics  = ttf_u16(data + hhea.offset + 34);
    uint16_t index_to_loc_format = ttf_u16(data + head.offset + 50);
    if (num_glyphs == 0 || num_long_h_metrics == 0 || num_long_h_metrics > num_glyphs ||
        index_to_loc_format > 1) {
        return false;
    }

    size_t hmtx_min = (size_t)num_long_h_metrics * 4 + (size_t)(num_glyphs - num_long_h_metrics) * 2;
    size_t loca_min = (size_t)(num_glyphs + 1) * (index_to_loc_format == 0 ? 2 : 4);
    if (hmtx.length < hmtx_min || loca.length < loca_min) { return false; }
    if (!ttf_validate_cmap(data, &cmap)) { return false; }
    if (!ttf_validate_glyf(data, &glyf, &loca, num_glyphs, index_to_loc_format)) { return false; }

    *font_offset_out = 0;
    return true;
}

static char *ttf_alloc_file_buffer(size_t bytes)
{
    size_t pages = PADDING_UP(bytes, PAGE_SIZE) / PAGE_SIZE;
    uint64_t phys = alloc_frames(pages);
    if (phys == 0) {
        return NULL;
    }
    return (char *)phys_to_virt(phys);
}

static void ttf_free_file_buffer(char *buffer, size_t bytes)
{
    if (buffer == NULL || bytes == 0) {
        return;
    }
    free_frames((uint64_t)virt_to_phys((uint64_t)buffer), PADDING_UP(bytes, PAGE_SIZE) / PAGE_SIZE);
}

void ttf_free_font_file(TTFLoadedFont *loaded)
{
    if (loaded->node)
    {
        vfs_node_t node = loaded->node;
        loaded->node = NULL;
        vfs_close(node);
    }
    char *buffer = loaded->buffer;
    size_t bytes = loaded->allocation_size;
    loaded->buffer = NULL;
    loaded->allocation_size = 0;
    ttf_free_file_buffer(buffer, bytes);
    loaded->info = {};
}

static int ttf_read_font_file(const char *path, TTFLoadedFont *loaded, const TTFTrustedFont *trusted)
{
    vfs_node_t v = vfs_open(path);
    if (!v)
    {
        write_serial_fmt("init_ttf: cannot open '%s'\n", path);
        return -ENOENT;
    }

    loaded->node = v;

    size_t size = v->size;
    if (size == 0 || size > 32 * 1024 * 1024 || size > (size_t)-1 - PAGE_SIZE ||
        (trusted && size != trusted->bytes))
    {
        write_serial_fmt("init_ttf: invalid font size '%s' (%u bytes)\n", path, (unsigned)size);
        ttf_free_font_file(loaded);
        return -EINVAL;
    }

    size_t allocation_size = size + PAGE_SIZE;
    char  *buffer = ttf_alloc_file_buffer(allocation_size);
    loaded->buffer = buffer;
    loaded->allocation_size = allocation_size;
    loaded->file_size = size;
    uint64_t read_begin = nanoTime();
    if (!buffer)
    {
        write_serial_fmt("init_ttf: cannot allocate '%s' (%u bytes)\n", path, (unsigned)size);
        ttf_free_font_file(loaded);
        return -ENOMEM;
    }
    memset(buffer, 0, allocation_size);

    size_t got = vfs_read(v, (uint8_t *)buffer, 0, size);
    uint64_t read_end = nanoTime();
    loaded->node = NULL;
    vfs_close(v);
    if (got != size)
    {
        write_serial_fmt("init_ttf: short read '%s' expected=%u got=%u\n", path, (unsigned)size, (unsigned)got);
        ttf_free_font_file(loaded);
        return -EIO;
    }

    if (trusted)
    {
        unsigned char digest[32];
        if (mbedtls_sha256((const unsigned char *)buffer, size, digest, 0) != 0 ||
            memcmp(digest, trusted->sha256, sizeof(digest)) != 0)
        {
            write_serial_fmt("TTF: content does not match trusted resource '%s'\n", path);
            ttf_free_font_file(loaded);
            return -EACCES;
        }
    }

    uint32_t font_offset = 0;
    if (!ttf_validate_font_data((uint8_t *)buffer, size, &font_offset))
    {
        write_serial_fmt("init_ttf: rejected unsafe or unsupported font '%s' magic=%02x%02x%02x%02x\n", path,
                         (uint8_t)buffer[0], (uint8_t)buffer[1], (uint8_t)buffer[2], (uint8_t)buffer[3]);
        ttf_free_font_file(loaded);
        return -EINVAL;
    }

    uint64_t init_begin  = nanoTime();
    bool     ok          = stbtt_InitFont(&loaded->info, (uint8_t *)buffer, (int)font_offset);
    uint64_t init_end    = nanoTime();
    if (!ok)
    {
        write_serial_fmt("init_ttf: invalid font '%s' magic=%02x%02x%02x%02x\n", path, (uint8_t)buffer[0],
                         (uint8_t)buffer[1], (uint8_t)buffer[2], (uint8_t)buffer[3]);
        ttf_free_font_file(loaded);
        return -EINVAL;
    }

    write_serial_fmt("TTF: loaded '%s' size=%u read=%llums init=%llums magic=%02x%02x%02x%02x\n", path,
                     (unsigned)size, (read_end - read_begin) / 1000000ULL, (init_end - init_begin) / 1000000ULL,
                     (uint8_t)buffer[0], (uint8_t)buffer[1], (uint8_t)buffer[2], (uint8_t)buffer[3]);

    return 0;
}

int ttf_load_trusted_font(uint32_t role, TTFLoadedFont *loaded)
{
    if (role >= sizeof(trusted_fonts) / sizeof(trusted_fonts[0])) return -EINVAL;
    char path[96];
    snprintf(path, sizeof(path), "/system/resources/font/%s", trusted_fonts[role].name);
    return ttf_read_font_file(path, loaded, &trusted_fonts[role]);
}

static bool ttf_load_font_file(const char *path, char **buffer_out, stbtt_fontinfo *font_out)
{
    TTFLoadedFont loaded = {};
    if (ttf_read_font_file(path, &loaded, NULL) < 0) return false;
    *buffer_out = loaded.buffer;
    *font_out = loaded.info;
    return true;
}

SHEET_BUFFER LCD_AlphaBlend(SHEET_BUFFER foreground_color, SHEET_BUFFER background_color, uint8_t alpha)
{
    G2DColor result =
        g2d_blend_coverage({foreground_color.r, foreground_color.g, foreground_color.b, foreground_color.a},
                           {background_color.r, background_color.g, background_color.b, background_color.a}, alpha);
    return {result.r, result.g, result.b, result.a};
}

void set_size(int s1) {}

int roundf(double n)
{
    // 若为负数，则先化为正数再进行四舍五入
    if (n > 0)
        return n - int(n) >= 0.5 ? int(n) + 1 : int(n);
    else
        return -n - int(-n) >= 0.5 ? -(int(-n) + 1) : -int(-n);
}

static bool ttf_measure_font(stbtt_fontinfo *font_info, int *word, int size, unsigned *width, unsigned *height)
{
    if (font_info == NULL || word == NULL || size <= 0 || size > 256 || font_info->numGlyphs <= 0) return false;

    float scale = stbtt_ScaleForPixelHeight(font_info, size * 2.0f);
    int ascent = 0;
    int descent = 0;
    int line_gap = 0;
    stbtt_GetFontVMetrics(font_info, &ascent, &descent, &line_gap);
    ascent = roundf(ascent * scale);
    descent = roundf(descent * scale);

    int x = 0;
    int render_right = 0;
    int offset_x = 0;
    bool first_glyph = true;
    for (int i = 0; word[i] != 0; ++i)
    {
        int glyph = stbtt_FindGlyphIndex(font_info, word[i]);
        if (glyph < 0 || glyph >= font_info->numGlyphs) glyph = 0;

        int advance_width = 0;
        stbtt_GetGlyphHMetrics(font_info, glyph, &advance_width, NULL);
        int c_x1, c_y1, c_x2, c_y2;
        stbtt_GetGlyphBitmapBox(font_info, glyph, scale, scale, &c_x1, &c_y1, &c_x2, &c_y2);
        if (first_glyph)
        {
            offset_x = -c_x1;
            first_glyph = false;
        }
        int glyph_width = c_x2 - c_x1;
        if (glyph_width > 0) render_right = MAX(render_right, x + c_x1 + offset_x + glyph_width);

        x += roundf(advance_width * scale);
        int next_glyph = stbtt_FindGlyphIndex(font_info, word[i + 1]);
        if (next_glyph < 0 || next_glyph >= font_info->numGlyphs) next_glyph = 0;
        x += roundf(stbtt_GetGlyphKernAdvance(font_info, glyph, next_glyph) * scale);
        if (x + offset_x >= 2560) break;
    }

    *width = (unsigned)MIN(2560, MAX(0, MAX(render_right, x + offset_x)));
    *height = (unsigned)MIN(1440, MAX(0, (int)((float)(ascent - descent + line_gap * scale))));
    return true;
}

void TTF_Measure(int *buf, unsigned *width, unsigned *height, int size)
{
    if (!ttf_measure_font(&font, buf, size, width, height))
    {
        *width = 0;
        *height = 0;
    }
}

void TTF_Measure_c(int *buf, unsigned *width, unsigned *height, int size)
{
    if (!ttf_measure_font(&font_c, buf, size, width, height))
    {
        *width = 0;
        *height = 0;
    }
}

unsigned char *TTF_PrintFont(stbtt_fontinfo *font_info, int *buf, unsigned *width, unsigned *heigh, int size);

unsigned char *TTF_Print(int *buf, unsigned *width, unsigned *heigh, int size)
{
    return TTF_PrintFont(&font, buf, width, heigh, size);
}

unsigned char *TTF_PrintFont(stbtt_fontinfo *font_info, int *buf, unsigned *width, unsigned *heigh, int size)
{
    if (!ttf_measure_font(font_info, buf, size, width, heigh))
    {
        *width = 0;
        *heigh = 0;
        return NULL;
    }

    /* "STB"的 unicode 编码 */
    int *word = buf;
    float scale = stbtt_ScaleForPixelHeight(font_info, size * 2.0f);
    int ascent = 0;
    int descent = 0;
    int line_gap = 0;
    stbtt_GetFontVMetrics(font_info, &ascent, &descent, &line_gap);
    ascent = roundf(ascent * scale);
    descent = roundf(descent * scale);

    unsigned bitmap_w = *width > 0 ? *width : 1;
    unsigned bitmap_h = *heigh > 0 ? *heigh : 1;
    size_t bitmap_bytes = (size_t)bitmap_w * bitmap_h;
    unsigned char *bitmap = (unsigned char *)malloc(bitmap_bytes);
    if (!bitmap) return NULL;
    memset(bitmap, 0, bitmap_bytes);

    int x = 0;
    int render_right = 0;
    int offset_x = 0;
    bool first_glyph = true;
    /* 第二遍实际栅格化字符 */
    for (int i = 0; word[i] != 0; ++i)
    {
        int glyph = stbtt_FindGlyphIndex(font_info, word[i]);
        if (glyph < 0 || glyph >= font_info->numGlyphs) { glyph = 0; }

        /**
		 * 获取水平方向上的度量
		 * advanceWidth：字宽；
		 * 字形绘制位置使用 bitmap box 的 x1，不能直接使用 left side bearing。
		 */
        int advanceWidth    = 0;
        stbtt_GetGlyphHMetrics(font_info, glyph, &advanceWidth, NULL);

        /* 获取字符的边框（边界） */
        int c_x1, c_y1, c_x2, c_y2;
        stbtt_GetGlyphBitmapBox(font_info, glyph, scale, scale, &c_x1, &c_y1, &c_x2, &c_y2);

        /* 计算位图的y (不同字符的高度不同） */
        int y = ascent + c_y1;

        /* 渲染字符 */
        if (first_glyph)
        {
            offset_x = -c_x1;
            first_glyph = false;
        }
        int glyph_w = c_x2 - c_x1;
        int glyph_h = c_y2 - c_y1;
        int dst_x   = x + c_x1 + offset_x;
        int dst_y   = y;
        if (glyph_w > 0 && glyph_h > 0 && glyph_w <= (int)bitmap_w && glyph_h <= (int)bitmap_h) {
            render_right = MAX(render_right, dst_x + glyph_w);
            if (dst_x >= 0 && dst_y >= 0 && dst_x + glyph_w <= (int)bitmap_w && dst_y + glyph_h <= (int)bitmap_h) {
                stbtt_MakeGlyphBitmap(font_info, bitmap + dst_y * bitmap_w + dst_x, glyph_w, glyph_h, bitmap_w,
                                      scale, scale, glyph);
            } else {
                int copy_x0 = MAX(0, -dst_x);
                int copy_y0 = MAX(0, -dst_y);
                int copy_x1 = MIN(glyph_w, (int)bitmap_w - dst_x);
                int copy_y1 = MIN(glyph_h, (int)bitmap_h - dst_y);
                if (copy_x1 > copy_x0 && copy_y1 > copy_y0) {
                    unsigned char *glyph_bitmap = (unsigned char *)malloc((size_t)glyph_w * glyph_h);
                    if (glyph_bitmap == NULL) { continue; }
                    memset(glyph_bitmap, 0, (size_t)glyph_w * glyph_h);
                    stbtt_MakeGlyphBitmap(font_info, glyph_bitmap, glyph_w, glyph_h, glyph_w, scale, scale, glyph);
                    for (int gy = copy_y0; gy < copy_y1; ++gy) {
                        memcpy(bitmap + (dst_y + gy) * bitmap_w + dst_x + copy_x0,
                               glyph_bitmap + gy * glyph_w + copy_x0, copy_x1 - copy_x0);
                    }
                    free(glyph_bitmap);
                }
            }
        }

        /* 调整x */
        x += roundf(advanceWidth * scale);

        /* 调整字距 */
        int kern;
        int next_glyph = stbtt_FindGlyphIndex(font_info, word[i + 1]);
        if (next_glyph < 0 || next_glyph >= font_info->numGlyphs) { next_glyph = 0; }
        kern  = stbtt_GetGlyphKernAdvance(font_info, glyph, next_glyph);
        x    += roundf(kern * scale);
        if (x + offset_x >= (int)bitmap_w) break;
    }
    return bitmap;
}

void put_bitmap(SHEET_INFO *sht, SHEET *csheet, unsigned char *bitmap, unsigned x, unsigned y, unsigned width,
                unsigned heigh, unsigned bitmap_xsize, SHEET_BUFFER fc)
{
    // The caller pins the target, which may be an unpublished paint surface.
    // Rendering must not require membership in the compositor's sheet list.
    (void)sht;
    SHEET *front_p = csheet;
    if (front_p == NULL || front_p->buffer == NULL || bitmap == NULL ||
        x >= front_p->width || y >= front_p->height) return;

    unsigned clipped_width  = MIN(width, (unsigned)front_p->width - x);
    unsigned clipped_height = MIN(heigh, (unsigned)front_p->height - y);
    SHEET_BUFFER *SheetBuffer = (SHEET_BUFFER *)(front_p->buffer);
    for (unsigned j = 0; j < clipped_height; j++)
    {
        for (unsigned i = 0; i < clipped_width; i++)
        {
            uint8_t coverage = bitmap[j * bitmap_xsize + i];
            if (coverage == 0) continue;
            SHEET_BUFFER *dst = &SheetBuffer[(y + j) * front_p->width + (x + i)];
            uint32_t alpha = ((uint32_t)fc.a * coverage + 127) / 255;
            if (alpha == 0) continue;
            if (alpha == 255)
            {
                *dst = fc;
                continue;
            }
            uint32_t inv_alpha = 255 - alpha;
            if (dst->a == 255)
            {
                dst->r = (uint8_t)(((uint32_t)fc.r * alpha + (uint32_t)dst->r * inv_alpha + 127) / 255);
                dst->g = (uint8_t)(((uint32_t)fc.g * alpha + (uint32_t)dst->g * inv_alpha + 127) / 255);
                dst->b = (uint8_t)(((uint32_t)fc.b * alpha + (uint32_t)dst->b * inv_alpha + 127) / 255);
                continue;
            }
            uint32_t out_alpha = alpha + ((uint32_t)dst->a * inv_alpha + 127) / 255;
            if (out_alpha == 0) continue;
            dst->r = (uint8_t)(((uint32_t)fc.r * alpha + (uint32_t)dst->r * dst->a * inv_alpha / 255 + out_alpha / 2) /
                               out_alpha);
            dst->g = (uint8_t)(((uint32_t)fc.g * alpha + (uint32_t)dst->g * dst->a * inv_alpha / 255 + out_alpha / 2) /
                               out_alpha);
            dst->b = (uint8_t)(((uint32_t)fc.b * alpha + (uint32_t)dst->b * dst->a * inv_alpha / 255 + out_alpha / 2) /
                               out_alpha);
            dst->a = (uint8_t)out_alpha;
        }
    }
}

// Legacy entry points retain line-top anchoring; layout and clipping share the
// calibrated engine. Format a whole run before painting so UTF-8, fractional
// advances and kerning survive the former 127-byte writer boundary.
void ttf_draw_legacy(SHEET_INFO *sht, SHEET *sheet, const char *text, SHEET_BUFFER color,
                     int x, int y, int size, bool mono, bool refresh, uint32_t *width)
{
    if (width) { *width = 0; }
    if (!sht || !sheet || !text) { return; }
    XTextRequest request = {};
    request.style = {mono ? XTEXT_FONT_MONO : XTEXT_FONT_UI, (uint32_t)size, XTEXT_SIZE_NATIVE,
                     XTEXT_ANCHOR_LINE_TOP, XTEXT_REFERENCE_AUTO, 0};
    request.flags = XTEXT_INK_LEFT;
    request.x = x; request.y = y;
    request.color = ((uint32_t)color.a << 24) | ((uint32_t)color.r << 16) | ((uint32_t)color.g << 8) | color.b;
    XTextMetrics metrics;
    if (!ttf_text_draw(sheet, &request, text, &metrics)) { return; }
    if (width) { *width = (uint32_t)MAX(0, metrics.advance_x); }
    if (refresh && metrics.ink_right > metrics.ink_left && metrics.ink_bottom > metrics.ink_top) {
        int bx = getBX(sht, sheet), by = getBY(sht, sheet);
        refresh_part_sheet(sht, bx + x + metrics.ink_left, by + y + metrics.ink_top,
                           bx + x + metrics.ink_right, by + y + metrics.ink_bottom);
    }
}

struct TTFFormatBuffer
{
    char *text;
    size_t length, capacity;
    bool failed;
};

static uint8_t ttf_format_character(Writer *writer, char ch)
{
    TTFFormatBuffer *buffer = (TTFFormatBuffer *)writer->data;
    if (buffer->failed) { return 0; }
    if (buffer->length + 1 >= buffer->capacity) {
        size_t capacity = buffer->capacity ? buffer->capacity * 2 : 256;
        if (capacity > 262144) { buffer->failed = true; return 0; }
        char *text = (char *)realloc(buffer->text, capacity);
        if (!text) { buffer->failed = true; return 0; }
        buffer->text = text; buffer->capacity = capacity;
    }
    buffer->text[buffer->length++] = ch;
    return 1;
}

void ttf_vformat_legacy(SHEET_INFO *sht, SHEET *sheet, SHEET_BUFFER color, int x, int y, int size,
                        bool mono, uint32_t *width, const char *fmt, va_list args)
{
    TTFFormatBuffer buffer = {};
    Writer writer = {.data = &buffer, .handler = ttf_format_character};
    vwprintf(&writer, fmt, args);
    if (!buffer.failed && buffer.text) {
        buffer.text[buffer.length] = 0;
        ttf_draw_legacy(sht, sheet, buffer.text, color, x, y, size, mono, true, width);
    }
    free(buffer.text);
}

void print_box_ttf(SHEET_INFO *sht, SHEET *sheet, char *text, SHEET_BUFFER color,
                   unsigned x, unsigned y, int size)
{
    ttf_draw_legacy(sht, sheet, text, color, (int)x, (int)y, size, false, true, NULL);
}

void print_box_ttfl(SHEET_INFO *sht, SHEET *sheet, char *text, SHEET_BUFFER color,
                    unsigned x, unsigned y, int size, uint32_t *width)
{
    ttf_draw_legacy(sht, sheet, text, color, (int)x, (int)y, size, false, true, width);
}

uint64_t calc_ttf_length(char *text, int size)
{
    return (uint64_t)text_measure_advance(text, size);
}

void print_fmt_box_ttf(SHEET_INFO *sht, SHEET *sheet, SHEET_BUFFER color, int x, int y, int size,
                       const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    ttf_vformat_legacy(sht, sheet, color, x, y, size, false, NULL, fmt, args);
    va_end(args);
}

void print_fmt_box_ttf(SHEET_INFO *sht, SHEET *sheet, SHEET_BUFFER color, int x, int y, int size,
                       uint32_t *width, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    ttf_vformat_legacy(sht, sheet, color, x, y, size, false, width, fmt, args);
    va_end(args);
}

void print_box_ttfl_deferred(SHEET_INFO *sht, SHEET *sheet, char *text, SHEET_BUFFER color,
                             unsigned x, unsigned y, int size, uint32_t *width)
{
    ttf_draw_legacy(sht, sheet, text, color, (int)x, (int)y, size, false, false, width);
}

void init_ttf()
{
    write_serial_string("Initializing Font...\n");
    if (!ttf_load_font_file("/system/resources/font/XJ380F.ttf", &ttf_buffer, &font)) {
        return;
    }
    set_size(16);
    if (!ttf_load_font_file("/system/resources/font/XJ380C.ttf", &ttf_buffer_c, &font_c)) {
        return;
    }
    set_size(16);

    write_serial_string("TTF Initialize Success.\n");
}
