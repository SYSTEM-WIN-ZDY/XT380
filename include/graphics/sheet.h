#ifndef _SHEET_H_
#define _SHEET_H_

#include <efi/fbc.h>
#include <graphics/GOP.hpp>
enum SystemSheetType
{
    FixedSheetType,
    MovableSheetType,
    NoEdgeWindowSheetType,
    TopWindowSheetType,
    TopSheetType
};

typedef struct
{
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a; // 在TempBuffer里，这个没用
} SHEET_BUFFER;

typedef struct
{
    uint8_t r;
    uint8_t g;
    uint8_t b;
} __attribute__((packed)) SHEET_BUFFER_WOA;

typedef struct
{
    uint8_t a;
    uint8_t r;
    uint8_t g;
    uint8_t b;
} SHEET_BUFFER_ARGB;

struct FoxLandPeek
{
    SHEET_BUFFER    *fl_peek_buffer;
    uint8_t         *peek_sign;
    uint16_t        *opaque_layer;
    bool             enabled;
};

typedef struct
{
    uint64_t queued_rects;
    uint64_t merged_rects;
    uint64_t flushed_rects;
    uint64_t flushed_pixels;
    uint64_t last_flush_ns;
    uint64_t max_flush_ns;
    uint8_t  max_queue_depth;
} SheetDamageStats;

typedef struct SHEET *SHEETP;

struct SHEET
{
    SHEETP   front;
    void    *buffer;
    int      bx, by;
    uint32_t width, height;
    uint32_t type;
    // uint16_t index;
    bool     is_change;
    SHEETP   next;
    uint64_t buffer_generation; // Backing storage version; moves do not invalidate paint surfaces.
};

typedef struct
{
    SHEET                   *start;
    void                    *temp_buffer;
    uint32_t                 scrx, scry;
    uint16_t                 sheet_num; // 图层数量 - 1
    FoxLandPeek              foxland;
    const FrameBufferConfig *fbc;
} SHEET_INFO;

#include <graphics/window/window.h>
#include <task/pcb.h>

typedef struct TASK_DOCK_BLOCK *TDB_t;

struct TASK_DOCK_BLOCK
{
    char        path[256]; // icon path
    uint64_t    icon; // Immutable task-dock cache generation, 0 is a placeholder.
    int         mcount;
    WINDOWLSP   windowls;
    bool        in_focus;
    bool        min_mode;
    int         bmx;
    int         bmy;
    TDB_t       next;
    uint64_t    dock_id; // Stable identity across layout snapshots and pointer captures.
};


void      init_sheet(const FrameBufferConfig &fbc, SHEET_INFO *sht);
SHEET    *allocate_sheet(uint32_t width, uint32_t height, uint32_t type);
void      publish_sheet(SHEET_INFO *sht, SHEET *sheet, uint32_t bx, uint32_t by, int16_t index, SHEET **result);
bool      create_sheet(SHEET_INFO *sht, uint32_t bx, uint32_t by, uint32_t x, uint32_t y, uint32_t type, int16_t index,
                       SHEET **csheet);
uint32_t  getBX(SHEET_INFO *sht, SHEET *csheet);
uint32_t  getBY(SHEET_INFO *sht, SHEET *csheet);
uint32_t  getXsize(SHEET_INFO *sht, SHEET *csheet);
uint32_t  getYsize(SHEET_INFO *sht, SHEET *csheet);
SHEET    *found_sheet(SHEET_INFO *sht, uint32_t x, uint32_t y);
// First visible non-cursor layer, including fixed overlays. Caller pins sheet lifetime.
SHEET    *hit_test_sheet(SHEET_INFO *sht, int x, int y);
SHEET    *found_sheetmb(SHEET_INFO *sht, uint32_t x, uint32_t y);
SHEET    *found_sheet_movable(SHEET_INFO *sht, uint32_t x, uint32_t y);
void      change_sheet_type(SHEET_INFO *sht, SHEET *csheet, uint32_t new_type);
SHEET    *get_sheet(SHEET_INFO *sht, SHEET *csheet);
bool      sheet_contains(SHEET_INFO *sht, SHEET *csheet);
void      lock_sheet_manager();
void      unlock_sheet_manager();
void      sheet_manager_note_mutation();
// Bounded copy under the metadata lock; no source pointers survive the snapshot.
struct SheetCursorSnapshot
{
    int32_t x, y;
    uint32_t width, height;
    uint32_t rgba[64 * 64];
};
bool sheet_cursor_snapshot(SheetCursorSnapshot *snapshot);
bool sheet_cursor_is_separate();
void sheet_move_cursor(SHEET *cursor, int x, int y);
// Nonblocking compositor transaction. The caller requests a full repaint after
// switching, and waits for its presentation before making the native plane visible.
bool sheet_set_cursor_separate(bool separate);
void sheet_set_cursor_hidden(SHEET_INFO *sht, bool hidden);
void      setBX(SHEET_INFO *sht, SHEET *csheet, uint32_t num);
void      setBY(SHEET_INFO *sht, SHEET *csheet, uint32_t num);
void      lift_sheet(SHEET_INFO *sht, SHEET *csheet);
void      delete_sheet(SHEET_INFO *sht, SHEET *csheet);
void      refresh_sheet(SHEET_INFO *sht);
void      refresh_part_sheet(SHEET_INFO *sht, int bex1, int bey1, int bex2, int bey2);
struct G2DRect;
// Queue related half-open regions together. Rectangles are relative to the supplied origin.
void      refresh_sheet_regions(SHEET_INFO *sht, const G2DRect *regions, uint32_t count, int origin_x, int origin_y,
                               uint64_t perf_session = 0, uint64_t paint_token = 0);
void      flush_sheet_damage_queue(SHEET_INFO *sht);
void      flush_sheet_damage_queue_now(SHEET_INFO *sht);
// The graphics worker yielded CPU recording, rather than waiting on a fence.
// Sample only on that worker, after its compositor call has returned.
bool      sheet_cpu_work_pending();
// Worker-only, after a flush. Excludes CPU recording and unstarted damage.
bool      sheet_gpu_work_pending();
bool      sheet_full_scene_pending();
// Copies a stable composed frame, or returns false when the compositor is busy.
bool      copy_screen_snapshot(SHEET_INFO *sht, SHEET_BUFFER *buffer, size_t pixel_capacity);
void      get_sheet_damage_stats(SheetDamageStats *stats);
uint32_t  get_hor();
uint32_t  get_ver();
void     *get_sheet_buffer(SHEET_INFO *sht, SHEET *csheet);
SHEET *found_sheet_byid(SHEET_INFO *sht, SHEET *csheet);

// graphics/draw.cpp
// auto      operator new(size_t size, void *ptr) -> void *;
// auto      operator new[](size_t size, void *ptr) -> void *;
// auto      operator delete(void *ptr, size_t size) -> void;
// auto      operator delete[](void *ptr, size_t size) -> void;
// auto      operator delete(void *ptr) -> void;
void      rect(const FrameBufferConfig &fbc, int x1, int y1, int x2, int y2, const PixelColor &c);
void      dot(const FrameBufferConfig &fbc, int x, int y, const PixelColor &c);

// graphics/draw_sheet.cpp
void draw_point(SHEET_INFO *sht, SHEET *csheet, int x, int y, const SHEET_BUFFER &color);
void draw_rect(SHEET_INFO *sht, SHEET *csheet, int x1, int y1, int x2, int y2, const SHEET_BUFFER &color);
void draw_line(SHEET_INFO *sht, SHEET *csheet, int x0, int y0, int x1, int y1, const SHEET_BUFFER &color);

void init_dock(SHEET_INFO *sht, SHEET *csheet);
void init_shortcut_dock(SHEET_INFO *sht, SHEET *csheet);
void draw_logo(SHEET_INFO *sht, SHEET *csheet, int xi, int yi);
void draw_studio_logo(SHEET_INFO *sht, SHEET *csheet, int xi, int yi);

void flush_task_dock();
void abort_task_dock_render_for_process(pcb_t process);
TDB_t prepare_task_dock_entry();
void register_task_dock(WINDOWLSP window, TDB_t entry);
void unregister_task_dock(WINDOWLSP window);
void focus_window_dock(WINDOWLSP win);
void change_task_dock_icon(WINDOWLSP win, const char *path, uint64_t icon);
void save_window_xy(WINDOWLSP win);
TDB_t find_dock_icon(int index);

void draw_app_message_box(char *title, char *text);

void draw_logo_menu();
void delete_logo_menu();
void abort_toast_for_process(pcb_t process);
void toast_manager_mark_process_exit(pcb_t process);
void toast_manager_flush();
void toast_set_background_alpha(uint8_t alpha);
bool toast_manager_handle_mouse_click(int x, int y);

#endif
