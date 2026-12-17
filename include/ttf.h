#pragma once
#include <proto.hpp>
#include <xtext.h>

struct TTFFontFace;

// Reference bounds are baseline-relative; ink bounds use the selected anchor.
bool ttf_text_metrics(const XTextStyle *style, const char *text, XTextMetrics *metrics);
bool ttf_text_metrics(const XTextStyle *style, const char *text, XTextMetrics *metrics, const TTFFontFace *face);
bool ttf_text_position(const XTextStyle *style, const char *text, uint32_t byte_offset, XTextMetrics *metrics);
bool ttf_text_position(const XTextStyle *style, const char *text, uint32_t byte_offset, XTextMetrics *metrics,
                       const TTFFontFace *face);
bool ttf_text_draw(SHEET *sheet, const XTextRequest *request, const char *text, XTextMetrics *metrics);
bool ttf_text_draw(SHEET *sheet, const XTextRequest *request, const char *text, XTextMetrics *metrics,
                   const TTFFontFace *face);
// Each clipped, straight-alpha layer is borrowed for this call. Apply them
// in order so each overlapping glyph rounds against the previous result.
inline constexpr unsigned ttf_text_composite_layers = 4;
using TTFTextComposite = bool (*)(SHEET *, int x, int y, int width, int height,
                                  SHEET_BUFFER *const *layers, unsigned count, void *context);
bool ttf_text_draw(SHEET *sheet, const XTextRequest *request, const char *text, XTextMetrics *metrics,
                   const TTFFontFace *face, TTFTextComposite composite, void *context = nullptr,
                   unsigned maximum_layers = 1);
bool text_measure(const char *text, int size, bool mono, XTextMetrics *metrics);
int text_measure_advance(const char *text, int size, bool mono = false);
int text_prefix_advance(const char *text, size_t bytes, int size, bool mono = false);
bool text_draw_label(SHEET *sheet, const char *text, SHEET_BUFFER color, int x, int y, int size,
                     bool mono = false);
bool text_draw_centered(SHEET *sheet, const char *text, SHEET_BUFFER color, int x, int y, int width,
                        int height, int size, bool mono = false);

// font/ttf/ttf.cpp
void print_box_ttf(SHEET_INFO *sht, SHEET *csheet, char *buf, SHEET_BUFFER fc, unsigned x, unsigned y, int size);
void print_box_ttfl(SHEET_INFO *sht, SHEET *csheet, char *buf, SHEET_BUFFER fc,
                   /*unsigned bc, */ unsigned x, unsigned y, int size, uint32_t *i_width);
void print_box_ttfl_deferred(SHEET_INFO *sht, SHEET *csheet, char *buf, SHEET_BUFFER fc, unsigned x, unsigned y,
                             int size, uint32_t *i_width);
void print_fmt_box_ttf(SHEET_INFO *sht, SHEET *csheet, SHEET_BUFFER fc, int x, int y, int size, const char *fmt,
                       ...);
void print_fmt_box_ttf(SHEET_INFO *sht, SHEET *csheet, SHEET_BUFFER fc, int x, int y, int size, uint32_t *i_width, const char *fmt,
                       ...);
                       
void print_box_ttf_c(SHEET_INFO *sht, SHEET *csheet, char *buf, SHEET_BUFFER fc,
				   /*unsigned bc, */ unsigned x, unsigned y, int size);
void print_box_ttfl_c_deferred(SHEET_INFO *sht, SHEET *csheet, char *buf, SHEET_BUFFER fc, unsigned x, unsigned y,
                               int size, uint32_t *i_width);
void init_ttf();
void TTF_Measure(int *buf, unsigned *width, unsigned *height, int size);
void TTF_Measure_c(int *buf, unsigned *width, unsigned *height, int size);
// Returns an owned grayscale glyph coverage mask; caller frees it outside spin locks.
unsigned char *TTF_Print(int *buf, unsigned *width, unsigned *height, int size);

// 劲爆美味！
uint64_t calc_ttf_length(char *str, int size);

typedef struct FbTTFWriterData
{
    SHEET_INFO  *sht;
    SHEET      *ct_sheet;
    SHEET_BUFFER color;
    int          start_x;
    int          start_y;
    int          x;
    int          y;
    int          size;
    uint32_t    *i_width;

    // 缓冲区设计
    Rune   *rune_buf;      // Rune缓冲区指针
    size_t  rune_buf_size; // Rune缓冲区总大小
    char   *buf;           // 缓冲区指针
    size_t  idx;           // 当前写入位置
    size_t  buf_size;      // 缓冲区总大小
    uint8_t flush;         // 刷新标志
} FbTTFWriterData;
