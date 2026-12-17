#include "stb_ttf.h"
#include <ttf.h>

char *ttf_buffer_c;
stbtt_fontinfo font_c;

unsigned char *TTF_PrintFont(stbtt_fontinfo *, int *, unsigned *, unsigned *, int);
void ttf_draw_legacy(SHEET_INFO *, SHEET *, const char *, SHEET_BUFFER, int, int, int, bool, bool, uint32_t *);
void ttf_vformat_legacy(SHEET_INFO *, SHEET *, SHEET_BUFFER, int, int, int, bool, uint32_t *, const char *, va_list);

unsigned char *TTF_Print_c(int *text, unsigned *width, unsigned *height, int size)
{
    return TTF_PrintFont(&font_c, text, width, height, size);
}

void print_box_ttf_c(SHEET_INFO *sht, SHEET *sheet, char *text, SHEET_BUFFER color,
                     unsigned x, unsigned y, int size)
{
    ttf_draw_legacy(sht, sheet, text, color, (int)x, (int)y, size, true, true, NULL);
}

void print_fmt_box_ttf_c(SHEET_INFO *sht, SHEET *sheet, SHEET_BUFFER color, int x, int y, int size,
                         const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    ttf_vformat_legacy(sht, sheet, color, x, y, size, true, NULL, fmt, args);
    va_end(args);
}

void print_box_ttfl_c_deferred(SHEET_INFO *sht, SHEET *sheet, char *text, SHEET_BUFFER color,
                               unsigned x, unsigned y, int size, uint32_t *width)
{
    ttf_draw_legacy(sht, sheet, text, color, (int)x, (int)y, size, true, false, width);
}
