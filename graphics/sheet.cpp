#include <graphics/alpha_bounds.h>
#include <graphics/accel2d.h>
#include <graphics/accel2d_damage.h>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_image.h>
#include <graphics/gpu_runtime.h>
#include <graphics/diagnostic_log.h>
#include <graphics/managed_compositor.h>
#include <graphics/window_gpu.h>
#include <graphics/occlusion.h>
#include <graphics/perf.h>
#include <graphics/pixel_publish.h>
#include <graphics/rect_partition.h>
#include <graphics/ime.h>
#include <graphics/permissions.h>
#include <graphics/animation.h>
#include <graphics/highlight.h>
SHEET *ime_ct_sheet_img = NULL;
#include <graphics/GOP.hpp>
#include <graphics/sheet.h>
#include <fbdev.h>
#include <proto.hpp>
#include <cpu/lock.h>
#include <graphics/retained_image.h>
bool SheetIsRefreshing = false;
bool SheetIsCreating   = false;
extern SHEET *mouse_ct_sheet_img;
extern SHEET *dock_ct_sheet;

typedef struct
{
    int x1;
    int y1;
    int x2;
    int y2;
} SheetDamageRect;

struct SheetPaintTrace
{
    uint64_t session, token;
};

enum
{
    SHEET_DAMAGE_QUEUE_CAPACITY = 32,
    SHEET_DAMAGE_MERGE_GAP = 24,
    SHEET_DAMAGE_MERGE_MAX_WASTE_PERCENT = 45,
    SHEET_DAMAGE_LARGE_RECT_PERCENT = 70,
    SHEET_FRAME_INTERVAL_NS = 16666666ULL,
    SHEET_GPU_FRAME_INTERVAL_NS = 8333333ULL,
};

typedef struct
{
    SHEET_INFO      *sht;
    SheetDamageRect  rects[SHEET_DAMAGE_QUEUE_CAPACITY];
    uint8_t          count;
    bool             pending;
    gpu::FrameRequestTime timing;
    SheetPaintTrace  paint;
} SheetDamageQueueState;

static spin_t               g_sheet_damage_lock = SPIN_INIT;
static volatile long        g_sheet_flush_busy  = 0;
static spin_t               g_sheet_manager_lock = SPIN_INIT;
static volatile uint64_t     g_sheet_generation = 0;
static SheetDamageQueueState g_sheet_damage_queue{};
static SheetDamageStats      g_sheet_damage_stats = {};
static uint64_t              g_sheet_frame_slot_ns = 0;
static uint64_t              g_sheet_last_animation_ns = 0;

void lock_sheet_manager()
{
    spin_lock(&g_sheet_manager_lock);
}

void unlock_sheet_manager()
{
    spin_unlock(&g_sheet_manager_lock);
}

void sheet_manager_note_mutation()
{
    // Snapshot composition uses this generation to reject metadata captured
    // across a sheet create/delete/reorder/move/resize transaction.
    __atomic_add_fetch(&g_sheet_generation, 1ULL, __ATOMIC_RELEASE);
}

static void move_system_sheet_to_tail_locked(SHEET_INFO *sht, SHEET *sheet)
{
    if (!sht || !sheet || !sheet->next) return;
    if (sheet->front) sheet->front->next = sheet->next;
    else sht->start = sheet->next;
    sheet->next->front = sheet->front;
    SHEET *tail = sht->start;
    while (tail->next) tail = tail->next;
    tail->next = sheet; sheet->front = tail; sheet->next = NULL;
}

static void keep_mouse_sheet_on_top_locked(SHEET_INFO *sht, SHEET *)
{
    move_system_sheet_to_tail_locked(sht, ime_ct_sheet_img);
    move_system_sheet_to_tail_locked(sht, permission_ct_sheet_img);
    move_system_sheet_to_tail_locked(sht, mouse_ct_sheet_img);
}

static bool sheet_flush_try_begin()
{
    unsigned char busy;
    asm volatile("lock btsq $0, %1\n\t"
                 "setc %0\n\t"
                 : "=q"(busy), "+m"(g_sheet_flush_busy)
                 :
                 : "memory", "cc");
    return !busy;
}

static void sheet_flush_end()
{
    asm volatile("lock btrq $0, %0\n\t"
                 : "+m"(g_sheet_flush_busy)
                 :
                 : "memory", "cc");
}

static bool g_cursor_separate;
static bool g_cursor_hidden;

void sheet_set_cursor_hidden(SHEET_INFO *sht, bool hidden)
{
    lock_sheet_manager();
    const bool changed = g_cursor_hidden != hidden;
    g_cursor_hidden = hidden;
    const SHEET *cursor = mouse_ct_sheet_img;
    const int x = cursor ? cursor->bx : 0, y = cursor ? cursor->by : 0;
    const int width = cursor ? int(cursor->width) : 0, height = cursor ? int(cursor->height) : 0;
    const bool separate = g_cursor_separate;
    if (changed) sheet_manager_note_mutation();
    unlock_sheet_manager();
    if (changed && !separate && sht && width > 0 && height > 0)
        refresh_part_sheet(sht, x, y, x + width, y + height);
}

bool sheet_cursor_is_separate()
{
    return __atomic_load_n(&g_cursor_separate, __ATOMIC_ACQUIRE);
}

void sheet_move_cursor(SHEET *cursor, int x, int y)
{
    if (!cursor) return;
    lock_sheet_manager();
    cursor->bx = x; cursor->by = y;
    // An independent pointer is not part of scene capture. Its motion must
    // not invalidate/retry a multi-chunk window snapshot on another CPU.
    if (!g_cursor_separate || cursor != mouse_ct_sheet_img) sheet_manager_note_mutation();
    unlock_sheet_manager();
}

bool sheet_set_cursor_separate(bool separate)
{
    if (!sheet_flush_try_begin()) return false;
    lock_sheet_manager();
    __atomic_store_n(&g_cursor_separate, separate, __ATOMIC_RELEASE);
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    sheet_flush_end();
    return true;
}

bool sheet_cursor_snapshot(SheetCursorSnapshot *snapshot)
{
    if (!snapshot) return false;
    lock_sheet_manager();
    const SHEET *cursor = mouse_ct_sheet_img;
    const bool valid = cursor && cursor->buffer && cursor->width && cursor->height &&
                       cursor->width <= 64 && cursor->height <= 64;
    if (valid)
    {
        snapshot->x = cursor->bx; snapshot->y = cursor->by;
        snapshot->width = cursor->width; snapshot->height = cursor->height;
        const size_t bytes = size_t(cursor->width) * cursor->height * sizeof(SHEET_BUFFER);
        if (g_cursor_hidden) memset(snapshot->rgba, 0, bytes);
        else memcpy(snapshot->rgba, cursor->buffer, bytes);
    }
    unlock_sheet_manager();
    return valid;
}

static inline int rect_min_int(int a, int b)
{
    return a < b ? a : b;
}

static inline int rect_max_int(int a, int b)
{
    return a > b ? a : b;
}

static inline void sheet_damage_rect_set(SheetDamageRect *rect, int x1, int y1, int x2, int y2)
{
    rect->x1 = x1;
    rect->y1 = y1;
    rect->x2 = x2;
    rect->y2 = y2;
}

static inline void sheet_damage_rect_union_into(SheetDamageRect *dst, const SheetDamageRect *src)
{
    dst->x1 = rect_min_int(dst->x1, src->x1);
    dst->y1 = rect_min_int(dst->y1, src->y1);
    dst->x2 = rect_max_int(dst->x2, src->x2);
    dst->y2 = rect_max_int(dst->y2, src->y2);
}

static inline uint64_t sheet_damage_rect_area(const SheetDamageRect *rect)
{
    return (uint64_t)(rect->x2 - rect->x1) * (uint64_t)(rect->y2 - rect->y1);
}

static inline bool sheet_damage_rect_empty(const SheetDamageRect *rect)
{
    return rect == NULL || rect->x1 >= rect->x2 || rect->y1 >= rect->y2;
}

static inline bool sheet_damage_rect_close_enough(const SheetDamageRect *a, const SheetDamageRect *b)
{
    return a->x1 <= b->x2 + SHEET_DAMAGE_MERGE_GAP && b->x1 <= a->x2 + SHEET_DAMAGE_MERGE_GAP &&
           a->y1 <= b->y2 + SHEET_DAMAGE_MERGE_GAP && b->y1 <= a->y2 + SHEET_DAMAGE_MERGE_GAP;
}

static inline bool sheet_damage_should_merge(const SheetDamageRect *a, const SheetDamageRect *b)
{
    // Even intersecting thin rectangles can have an enormous bounding
    // box. Apply the same area bound to touching, overlapping and nearby damage.
    if (!sheet_damage_rect_close_enough(a, b)) return false;

    SheetDamageRect merged = *a;
    sheet_damage_rect_union_into(&merged, b);

    uint64_t area_a = sheet_damage_rect_area(a);
    uint64_t area_b = sheet_damage_rect_area(b);
    uint64_t merged_area = sheet_damage_rect_area(&merged);
    uint64_t source_area = area_a + area_b;
    if (merged_area <= source_area) return true;

    uint64_t waste = merged_area - source_area;
    return waste * 100 <= source_area * SHEET_DAMAGE_MERGE_MAX_WASTE_PERCENT;
}

static void sheet_damage_queue_compact_locked(SheetDamageQueueState *queue)
{
    for (uint8_t i = 0; i < queue->count; ++i)
    {
        for (uint8_t j = i + 1; j < queue->count;)
        {
            if (!sheet_damage_should_merge(&queue->rects[i], &queue->rects[j]))
            {
                ++j;
                continue;
            }

            sheet_damage_rect_union_into(&queue->rects[i], &queue->rects[j]);
            g_sheet_damage_stats.merged_rects++;
            queue->rects[j] = queue->rects[queue->count - 1];
            queue->count--;
        }
    }

    queue->pending = queue->count != 0;
    if (!queue->pending) {
        queue->sht = NULL;
    }
}

static void sheet_damage_queue_push_locked(SheetDamageQueueState *queue, SHEET_INFO *sht, int x1, int y1, int x2, int y2)
{
    if (queue->pending && queue->sht != sht)
    {
        // Current callers use a single compositor. If another sheet manager
        // starts sharing this queue, keep correctness by falling back to
        // immediate coalescing on the existing owner first.
        SheetDamageRect merged = queue->rects[0];
        for (uint8_t i = 1; i < queue->count; ++i)
        {
            sheet_damage_rect_union_into(&merged, &queue->rects[i]);
        }
        queue->rects[0] = merged;
        queue->count    = queue->count ? 1 : 0;
        queue->pending  = queue->count != 0;
    }

    queue->sht = sht;
    g_sheet_damage_stats.queued_rects++;

    SheetDamageRect rect;
    sheet_damage_rect_set(&rect, x1, y1, x2, y2);

    uint64_t screen_area = (uint64_t)sht->scrx * (uint64_t)sht->scry;
    if (screen_area != 0 && sheet_damage_rect_area(&rect) * 100 >= screen_area * SHEET_DAMAGE_LARGE_RECT_PERCENT)
    {
        sheet_damage_rect_set(&rect, 0, 0, (int)sht->scrx, (int)sht->scry);
        queue->count = 0;
    }

    for (uint8_t i = 0; i < queue->count;)
    {
        if (!sheet_damage_should_merge(&queue->rects[i], &rect))
        {
            ++i;
            continue;
        }

        sheet_damage_rect_union_into(&rect, &queue->rects[i]);
        g_sheet_damage_stats.merged_rects++;
        queue->rects[i] = queue->rects[queue->count - 1];
        queue->count--;
    }

    if (queue->count < SHEET_DAMAGE_QUEUE_CAPACITY)
    {
        queue->rects[queue->count++] = rect;
        queue->pending = true;
        if (queue->count > g_sheet_damage_stats.max_queue_depth) g_sheet_damage_stats.max_queue_depth = queue->count;
        return;
    }

    uint8_t  best_index  = 0;
    uint64_t best_growth = (uint64_t)-1;
    uint64_t best_area = (uint64_t)-1;
    for (uint8_t i = 0; i < queue->count; ++i)
    {
        SheetDamageRect merged = queue->rects[i];
        sheet_damage_rect_union_into(&merged, &rect);
        uint64_t growth = sheet_damage_rect_area(&merged) - sheet_damage_rect_area(&queue->rects[i]);
        uint64_t area = sheet_damage_rect_area(&merged);
        if (growth < best_growth || (growth == best_growth && area < best_area))
        {
            best_growth = growth;
            best_area = area;
            best_index  = i;
        }
    }

    sheet_damage_rect_union_into(&queue->rects[best_index], &rect);
    g_sheet_damage_stats.merged_rects++;
    sheet_damage_queue_compact_locked(queue);
    if (queue->count > g_sheet_damage_stats.max_queue_depth) g_sheet_damage_stats.max_queue_depth = queue->count;
}

static size_t sheet_buffer_bytes(uint32_t width, uint32_t height)
{
    return (size_t)width * (size_t)height * sizeof(SHEET_BUFFER);
}

static void *alloc_shared_sheet_buffer(size_t bytes)
{
    // Sheet buffers are shared by the desktop flusher and syscall paths across
    // different CR3 contexts, so they must live in the shared kernel heap.
    void *buffer = calloc(1, bytes);
    if (buffer != NULL) return buffer;

    try_write_serial_fmt("Cannot allocate memory for shared sheet buffer. Requested bytes: %llu\n",
                         (unsigned long long)bytes);
    return NULL;
}

static bool is_valid_sheet_buffer(const void *buffer)
{
    return buffer != NULL && (uint64_t)buffer >= get_physical_memory_offset();
}

static bool clip_sheet_copy_region(const SHEET *dst_sheet, int *dst_x, int *dst_y,
                                   int *src_x, int *src_y, int *width, int *height)
{
    if (!dst_sheet || !is_valid_sheet_buffer(dst_sheet->buffer)) return false;

    int dx = *dst_x;
    int dy = *dst_y;
    int sx = *src_x;
    int sy = *src_y;
    int w  = *width;
    int h  = *height;

    if (w <= 0 || h <= 0) return false;

    if (dx < 0)
    {
        sx += -dx;
        w += dx;
        dx = 0;
    }
    if (dy < 0)
    {
        sy += -dy;
        h += dy;
        dy = 0;
    }

    if (dx >= (int)dst_sheet->width || dy >= (int)dst_sheet->height) return false;

    if (dx + w > (int)dst_sheet->width) w = (int)dst_sheet->width - dx;
    if (dy + h > (int)dst_sheet->height) h = (int)dst_sheet->height - dy;

    if (sx < 0 || sy < 0 || w <= 0 || h <= 0) return false;

    *dst_x  = dx;
    *dst_y  = dy;
    *src_x  = sx;
    *src_y  = sy;
    *width  = w;
    *height = h;
    return true;
}

static inline bool is_point_in_sheet_rect(const SHEET *sheet, int x, int y)
{
    if (sheet == NULL) return false;
    return sheet->bx <= x && sheet->bx + (int)sheet->width >= x && sheet->by <= y &&
           sheet->by + (int)sheet->height >= y;
}

static inline bool is_sheet_pixel_opaque_at(const SHEET *sheet, int x, int y)
{
    if (sheet == NULL || !is_valid_sheet_buffer(sheet->buffer)) return false;
    int lx = x - sheet->bx;
    int ly = y - sheet->by;
    if (lx < 0 || ly < 0 || lx >= (int)sheet->width || ly >= (int)sheet->height) return false;
    SHEET_BUFFER *buf = (SHEET_BUFFER *)sheet->buffer;
    return buf[ly * (int)sheet->width + lx].a != 0;
}

void init_foxland(SHEET_INFO *sht)
{
    sht->foxland.enabled        = false;
    sht->foxland.fl_peek_buffer = (SHEET_BUFFER *)calloc((size_t)sht->scrx * sht->scry, sizeof(SHEET_BUFFER));//不要乱用pagealloc
    sht->foxland.peek_sign      = (uint8_t *)calloc(sht->scrx * sht->scry, sizeof(uint8_t));
    sht->foxland.opaque_layer   = (uint16_t *)calloc(sht->scrx * sht->scry, sizeof(uint16_t));
    if (sht->foxland.fl_peek_buffer == NULL || sht->foxland.peek_sign == NULL || sht->foxland.opaque_layer == NULL)
    {
        write_serial_string("Foxland Peek disabled: allocation failed.\n");
        return;
    }
    sht->foxland.enabled =
        LoadPicture((SHEET_BUFFER *)sht->foxland.fl_peek_buffer, sht->scrx, sht->scry, "/system/resources/foxland/peek.png");
    if (!sht->foxland.enabled) write_serial_string("Foxland Peek disabled: /system/resources/foxland/peek.png unavailable.\n");
}
void init_sheet(const FrameBufferConfig &fbc, SHEET_INFO *sht)
{
    write_serial_string("Initializing Sheet Manager...\n");
    sht->fbc         = &fbc;
    sht->scrx        = fbc.horizontal_resolution;
    sht->scry        = fbc.vertical_resolution;
    sht->start       = NULL;
    size_t temp_buffer_bytes = sheet_buffer_bytes(sht->scrx, sht->scry);
    sht->temp_buffer = alloc_shared_sheet_buffer(temp_buffer_bytes);
    if (sht->temp_buffer == NULL)
    {
        write_serial_string("Sheet Manager critical buffer allocation failed. System halted.\n");
        while (1)
        {
            __asm__ __volatile__("hlt");
        }
    }
    sht->sheet_num            = -1;

    init_foxland(sht);

    write_serial_string("Sheet Manager Initialize Success.\n");
}

SHEET *allocate_sheet(uint32_t x, uint32_t y, uint32_t type)
{
    if (!x || !y || (size_t)x * y > (size_t)-1 / sizeof(SHEET_BUFFER)) return NULL;
    SHEET *new_sheet = (SHEET *)(malloc(sizeof(SHEET))); // 开辟内存空间
    if (new_sheet == NULL)
    {
        return NULL;
    }
    memset(new_sheet, 0, sizeof(SHEET));
    size_t buffer_bytes = sheet_buffer_bytes(x, y);
    new_sheet->buffer = alloc_shared_sheet_buffer(buffer_bytes);
    if (new_sheet->buffer == NULL)
    {
        free(new_sheet);
        return NULL;
    }

    new_sheet->width     = x;
    new_sheet->height    = y;
    new_sheet->type      = type;
    new_sheet->is_change = true;
    new_sheet->buffer_generation = 1;

    return new_sheet;
}

void publish_sheet(SHEET_INFO *sht, SHEET *new_sheet, uint32_t bx, uint32_t by, int16_t index, SHEET **sheet)
{
    new_sheet->bx = bx;
    new_sheet->by = by;
    lock_sheet_manager();
    SheetIsCreating = true;

    SHEET *previous = sht->start;
    if (previous)
    {
        // With no explicit height, insert below the reserved desktop overlay sheets.
        int reserved = 4 + (ime_ct_sheet_img ? 1 : 0) + (permission_ct_sheet_img ? 1 : 0);
        int steps = index > 0 ? index - 1 : sht->sheet_num - reserved;
        for (int i = 0; i < steps && previous->next; ++i)
        {
            if (previous->next == previous || previous->next == sht->start)
            {
                previous->next = NULL;
                break;
            }
            previous = previous->next;
        }
        new_sheet->next = previous->next;
        new_sheet->front = previous;
        if (new_sheet->next) new_sheet->next->front = new_sheet;
        previous->next = new_sheet;
    }
    else
    {
        sht->start = new_sheet;
    }
    *sheet = new_sheet;
    ++sht->sheet_num;
    keep_mouse_sheet_on_top_locked(sht, new_sheet);
    sheet_manager_note_mutation();
    SheetIsCreating = false;
    unlock_sheet_manager();
}

bool create_sheet(SHEET_INFO *sht, uint32_t bx, uint32_t by, uint32_t x, uint32_t y, uint32_t type, int16_t index,
                  SHEET **sheet)
{
    if (sheet != NULL) *sheet = NULL;
    if (sht == NULL || sheet == NULL || x == 0 || y == 0) return false;

    SHEET *prepared = allocate_sheet(x, y, type);
    if (!prepared) return false;
    publish_sheet(sht, prepared, bx, by, index, sheet);
    return true;
}

uint32_t getBX(SHEET_INFO *sht, SHEET *csheet)
{
    if (!csheet) return NULL;
    return csheet->bx;
}

uint32_t getBY(SHEET_INFO *sht, SHEET *csheet)
{
    if (!csheet) return NULL;
    return csheet->by;
}

uint32_t getXsize(SHEET_INFO *sht, SHEET *csheet)
{
    if (!csheet) return NULL;
    return csheet->width;
}

uint32_t getYsize(SHEET_INFO *sht, SHEET *csheet)
{
    if (!csheet) return NULL;
    return csheet->height;
}

SHEET *found_sheet(SHEET_INFO *sht, uint32_t x, uint32_t y)
{
    if (sht == NULL || sht->start == NULL) {
        return NULL;
    }

    SHEET *front_p = sht->start;
    while (true)
    {
        if (front_p->next == NULL)
        {
            while (true)
            {
                if (front_p->bx <= x && front_p->bx + front_p->width >= x && front_p->by <= y &&
                    front_p->by + front_p->height >= y)
                {
                    return front_p;
                }
                else if (front_p->front == NULL) { return NULL; }
                front_p = front_p->front;
            }
            return NULL;
        }
        front_p = front_p->next;
    }
}

SHEET *hit_test_sheet(SHEET_INFO *sht, int x, int y)
{
    if (sht == NULL || x < 0 || y < 0 || x >= (int)sht->scrx || y >= (int)sht->scry) return NULL;

    // Only metadata and one alpha sample per candidate are read under this lock.
    // The caller's window lifetime gate keeps the returned sheet alive afterward.
    lock_sheet_manager();
    SHEET *front_p = sht->start;
    while (front_p != NULL && front_p->next != NULL)
    {
        front_p = front_p->next;
    }

    while (front_p != NULL)
    {
        if (front_p != mouse_ct_sheet_img && is_point_in_sheet_rect(front_p, x, y) &&
            is_sheet_pixel_opaque_at(front_p, x, y))
            break;
        front_p = front_p->front;
    }
    unlock_sheet_manager();
    return front_p;
}

SHEET *found_sheetmb(SHEET_INFO *sht, uint32_t x, uint32_t y)
{
    SHEET *sheet = hit_test_sheet(sht, (int)x, (int)y);
    if (sheet != NULL && (sheet->type == MovableSheetType || sheet->type == NoEdgeWindowSheetType ||
                          sheet->type == TopWindowSheetType))
        return sheet;
    // Fixed overlays block the point; preserve the window-only query contract.
    return NULL;
}

SHEET *found_sheet_movable(SHEET_INFO *sht, uint32_t x, uint32_t y)
{
    if (sht == NULL || sht->start == NULL) {
        return NULL;
    }

    int px = (int)x;
    int py = (int)y;
    SHEET *front_p = sht->start;
    while (front_p->next != NULL) {
        front_p = front_p->next;
    }

    while (front_p != NULL)
    {
        if (!is_point_in_sheet_rect(front_p, px, py)) {
            front_p = front_p->front;
            continue;
        }
        if (front_p == mouse_ct_sheet_img) {
            front_p = front_p->front;
            continue;
        }
        if (!is_sheet_pixel_opaque_at(front_p, px, py)) {
            front_p = front_p->front;
            continue;
        }

        if (front_p->type == MovableSheetType)
        {
            if (front_p->bx + 22 <= px && front_p->bx + (int)front_p->width - 32 >= px &&
                front_p->by <= py && front_p->by + 22 >= py)
            {
                return front_p;
            }
            return NULL;
        }
        if (front_p->type == NoEdgeWindowSheetType)
        {
            return front_p;
        }
        if (front_p->type == TopWindowSheetType) {
            return NULL;
        }

        // 被其他可见图层（比如底栏）挡住时，不允许拖动其下层窗口。
        return NULL;
    }

    return NULL;
}

void change_sheet_type(SHEET_INFO *sht, SHEET *csheet, uint32_t new_type)
{
    if (!csheet) return;
    lock_sheet_manager();
    if (csheet->type != new_type)
    {
        csheet->type = new_type;
        sheet_manager_note_mutation();
    }
    unlock_sheet_manager();
}

SHEET *get_sheet(SHEET_INFO *sht, SHEET *csheet)
{
    return csheet;
}

bool sheet_contains(SHEET_INFO *sht, SHEET *csheet)
{
    if (sht == NULL || csheet == NULL) return false;

    SHEET *front_p = sht->start;
    while (front_p != NULL)
    {
        if (front_p == csheet) return true;
        front_p = front_p->next;
    }
    return false;
}

void setBX(SHEET_INFO *sht, SHEET *csheet, uint32_t num)
{
    if (!csheet) return;
    graphics_animation_cancel_position(csheet);
    lock_sheet_manager();
    if (csheet->bx != (int)num)
    {
        csheet->bx = num;
        sheet_manager_note_mutation();
    }
    unlock_sheet_manager();
}

void setBY(SHEET_INFO *sht, SHEET *csheet, uint32_t num)
{
    if (!csheet) return;
    graphics_animation_cancel_position(csheet);
    lock_sheet_manager();
    if (csheet->by != (int)num)
    {
        csheet->by = num;
        sheet_manager_note_mutation();
    }
    unlock_sheet_manager();
}

void delete_sheet(SHEET_INFO *sht, SHEET *csheet)
{
    if (sht == NULL || csheet == NULL) return;
    lock_sheet_manager();
    // A second removal may arrive after the first detached this identity. Do
    // not dereference it unless this manager still owns the node.
    if (!sheet_contains(sht, csheet))
    {
        unlock_sheet_manager();
        return;
    }
    SheetIsCreating = true;

    if (csheet->front == NULL)
    {
        sht->start = csheet->next;
        if (csheet->next) csheet->next->front = NULL;
    }
    else
    {
        csheet->front->next = csheet->next;
        if (csheet->next) csheet->next->front = csheet->front;
    }
    void *buffer = csheet->buffer;
    GfxRetainedImage *gpu_image = window_gpu_detach_locked(csheet);
    sht->sheet_num--;
    sheet_manager_note_mutation();
    SheetIsCreating = false;
    unlock_sheet_manager();

    // All compositor source references are scoped to a manager-locked chunk.
    // Detachment and generation publication retire both resources before any
    // later chunk can rediscover them. Allocation cleanup can then run with
    // the caller's IRQ state restored, without holding this metadata lock.
    gfx_retained_image_release(gpu_image);
    free(buffer);
    memset(csheet, 0, sizeof(SHEET));
    free(csheet);
}

static bool is_raiseable_window_sheet(const SHEET *sheet)
{
    return sheet != NULL && (sheet->type == MovableSheetType || sheet->type == NoEdgeWindowSheetType);
}

void lift_sheet(SHEET_INFO *sht, SHEET *csheet)
{
    if (sht == NULL || csheet == NULL) return;
    lock_sheet_manager();
    SheetIsCreating = true;
    if (!sheet_contains(sht, csheet) || csheet->front == NULL || !is_raiseable_window_sheet(csheet))
    {
        SheetIsCreating = false;
        unlock_sheet_manager();
        return;
    }

    SHEET *target = sht->start;
    for (SHEET *front_p = sht->start; front_p != NULL; front_p = front_p->next)
    {
        if (front_p != csheet && is_raiseable_window_sheet(front_p)) target = front_p;
    }

    if (target == NULL || target == csheet || target->next == csheet)
    {
        SheetIsCreating = false;
        unlock_sheet_manager();
        return;
    }

    csheet->front->next = csheet->next;
    if (csheet->next != NULL) csheet->next->front = csheet->front;

    csheet->next = target->next;
    if (csheet->next != NULL) csheet->next->front = csheet;
    target->next  = csheet;
    csheet->front = target;

    sheet_manager_note_mutation();
    SheetIsCreating = false;
    unlock_sheet_manager();
}

bool allow_to_flush = false;

void get_sheet_damage_stats(SheetDamageStats *stats)
{
    if (stats == NULL) return;
    spin_lock(&g_sheet_damage_lock);
    *stats = g_sheet_damage_stats;
    spin_unlock(&g_sheet_damage_lock);
}

static bool clip_refresh_region(SHEET_INFO *sht, int *bex1, int *bey1, int *bex2, int *bey2)
{
    if (sht == NULL) return false;
    if (*bex1 < 0) *bex1 = 0;
    if (*bey1 < 0) *bey1 = 0;
    if (*bex2 > (int)sht->scrx) *bex2 = sht->scrx;
    if (*bey2 > (int)sht->scry) *bey2 = sht->scry;
    if (*bex1 >= *bex2 || *bey1 >= *bey2) return false;
    return true;
}

static bool checked_size_mul(size_t a, size_t b, size_t *result)
{
    if (result == NULL) return false;
    if (a != 0 && b > (size_t)-1 / a) return false;
    *result = a * b;
    return true;
}

static bool checked_size_add(size_t a, size_t b, size_t *result)
{
    if (result == NULL) return false;
    if (b > (size_t)-1 - a) return false;
    *result = a + b;
    return true;
}

struct compose_entry
{
    int bx;
    int by;
    uint32_t width;
    uint32_t height;
    uint32_t type;
    int copy_x;
    int copy_y;
    int copy_width;
    int copy_height;
    SHEET_BUFFER *buffer;
    bool is_dock;
    G2DRect alpha_bounds;
    WindowGpuLayer gpu;
};

// The compositor's exclusive flush gate owns this scratch storage. Reuse it
// across rectangles and frames; allocation stays outside the sheet spin lock.
static compose_entry *g_compose_entries;
static size_t g_compose_entry_capacity;
static SHEET_BUFFER *g_compose_pixels;
static size_t g_compose_pixel_capacity;
static gpu::ManagedCompositor g_managed_compositor;
static gpu::OcclusionGrid g_sheet_occlusion;
static uint32_t *g_sheet_occlusion_tiles;
static size_t g_sheet_occlusion_capacity;
// A GPU-only full-frame handoff leaves the legacy CPU canvas stale. The next
// CPU-visible update rebuilds a complete scene from sheet snapshots before it
// can publish a partial rectangle.
static bool g_sheet_cpu_resync_needed;
// Protected by the flush gate. Keep a reference to the last presented native
// scene so screenshots do not need to recompose live (possibly unpublished)
// window pixels or hand the display back to the CPU path.
static G2DSurface *g_sheet_presented_gpu;
static uint64_t g_sheet_presented_gpu_epoch;

static void sheet_set_presented_gpu(G2DSurface *surface)
{
    if (surface) g2d_surface_retain(surface);
    g2d_surface_release(g_sheet_presented_gpu);
    g_sheet_presented_gpu = surface;
    ++g_sheet_presented_gpu_epoch;
}

static void release_compose_images()
{
    for (size_t i = 0; i < g_compose_entry_capacity; ++i)
        window_gpu_release_layer(&g_compose_entries[i].gpu);
}

static G2DStatus materialize_compose_images(size_t count, bool alpha_only = false)
{
    size_t cpu_bytes = 0, total_bytes = 0;
    for (size_t i = 0; i < count; ++i)
    {
        const auto &entry = g_compose_entries[i];
        if (entry.gpu.image && alpha_only && !entry.gpu.preserve_alpha) continue;
        size_t pixels, bytes;
        if (!checked_size_mul(size_t(entry.copy_width), size_t(entry.copy_height), &pixels) ||
            !checked_size_mul(pixels, sizeof(SHEET_BUFFER), &bytes) ||
            !checked_size_add(total_bytes, bytes, &total_bytes))
            return G2D_NO_MEMORY;
        if (!entry.gpu.image) cpu_bytes += bytes;
    }
    if (total_bytes == cpu_bytes) return G2D_OK;
    if (total_bytes > g_compose_pixel_capacity)
    {
        auto *replacement = static_cast<SHEET_BUFFER *>(malloc(total_bytes));
        if (!replacement) return G2D_NO_MEMORY;
        // The existing CPU snapshots stay valid across this growth. Append
        // readback storage only on the paths that need CPU pixels or alpha.
        if (cpu_bytes) memcpy(replacement, g_compose_pixels, cpu_bytes);
        for (size_t i = 0; i < count; ++i)
        {
            auto &entry = g_compose_entries[i];
            entry.buffer = entry.gpu.image ? nullptr : replacement + (entry.buffer - g_compose_pixels);
        }
        free(g_compose_pixels);
        g_compose_pixels = replacement;
        g_compose_pixel_capacity = total_bytes;
    }
    SHEET_BUFFER *readback = g_compose_pixels + cpu_bytes / sizeof(SHEET_BUFFER);
    for (size_t i = 0; i < count; ++i)
    {
        auto &entry = g_compose_entries[i];
        if (!entry.gpu.image || (alpha_only && !entry.gpu.preserve_alpha)) continue;
        entry.buffer = readback;
        readback += size_t(entry.copy_width) * entry.copy_height;
        G2DSurface *surface = gfx_retained_image_surface(entry.gpu.image);
        G2DStatus status = window_gpu_readback(entry.gpu);
        if (status == G2D_IMAGE_LOST)
        {
            window_gpu_retire_lost(entry.gpu);
            // This capture has no pixels to contribute for the retired layer.
            entry.alpha_bounds = {};
            continue;
        }
        G2DSurfaceMap map{};
        if (status == G2D_OK) status = g2d_cpu_wait_begin(surface, G2D_ACCESS_READ, &map, 1000000000ULL);
        if (status != G2D_OK) return status;
        for (int y = 0; y < entry.copy_height; ++y)
        {
            const auto *source = static_cast<const uint8_t *>(map.view.pixels) +
                uint64_t(entry.gpu.source.y + entry.copy_y + y) * map.view.desc.stride_bytes +
                uint64_t(entry.gpu.source.x + entry.copy_x) * 4;
            const unsigned red = map.view.desc.format == G2D_BGRA8888 ? 2 : 0;
            for (int x = 0; x < entry.copy_width; ++x)
                entry.buffer[size_t(y) * entry.copy_width + x] =
                    {source[x * 4 + red], source[x * 4 + 1], source[x * 4 + 2 - red],
                     entry.gpu.preserve_alpha ? source[x * 4 + 3] : uint8_t(255)};
        }
        g2d_cpu_end(&map, nullptr);
    }
    return G2D_OK;
}

static void prepare_sheet_occlusion(const G2DRect &damage, size_t entry_count, bool enabled)
{
    g_sheet_occlusion = {};
    if (!enabled || entry_count < 2 || entry_count >= ~uint32_t(0) ||
        uint64_t(damage.width) * damage.height <= 16384)
        return;
    const size_t cells = size_t((damage.width + 31) / 32) * ((damage.height + 31) / 32);
    if (cells > g_sheet_occlusion_capacity)
    {
        auto *replacement = static_cast<uint32_t *>(malloc(cells * sizeof(uint32_t)));
        if (!replacement) return; // Draw every layer if the optional plan cannot be prepared.
        free(g_sheet_occlusion_tiles);
        g_sheet_occlusion_tiles = replacement;
        g_sheet_occlusion_capacity = cells;
    }
    if (!g_sheet_occlusion.initialize(damage, g_sheet_occlusion_tiles, g_sheet_occlusion_capacity)) return;
    // Walk top to bottom so an opaque upper tile avoids scanning the CPU pixels below it.
    for (size_t layer = entry_count; layer > 0; --layer)
    {
        const auto &entry = g_compose_entries[layer - 1];
        const int x = entry.bx + entry.copy_x, y = entry.by + entry.copy_y;
        if (entry.gpu.image)
        {
            // The compositor overwrites this region with a native GPU copy.
            if (!entry.gpu.preserve_alpha)
                g_sheet_occlusion.cover_opaque(uint32_t(layer),
                                              {x, y, uint32_t(entry.copy_width), uint32_t(entry.copy_height)});
            continue;
        }
        G2DSurfaceView source{};
        if (g2d_view_init_packed(&source, entry.buffer, entry.copy_width, entry.copy_height, G2D_RGBA8888,
                                 G2D_ACCESS_READ) == G2D_OK)
            g_sheet_occlusion.cover(uint32_t(layer), x, y, source);
    }
}

static bool reserve_compose_storage(size_t entries, size_t pixel_bytes)
{
    if (entries > g_compose_entry_capacity)
    {
        size_t bytes;
        if (!checked_size_mul(entries, sizeof(compose_entry), &bytes)) return false;
        compose_entry *replacement = (compose_entry *)malloc(bytes);
        if (!replacement) return false;
        for (size_t i = 0; i < entries; ++i) replacement[i] = {};
        free(g_compose_entries);
        g_compose_entries = replacement;
        g_compose_entry_capacity = entries;
    }
    if (pixel_bytes > g_compose_pixel_capacity)
    {
        SHEET_BUFFER *replacement = (SHEET_BUFFER *)malloc(pixel_bytes);
        if (!replacement) return false;
        free(g_compose_pixels);
        g_compose_pixels = replacement;
        g_compose_pixel_capacity = pixel_bytes;
    }
    return true;
}

struct SheetCaptureRects
{
    G2DRect  cpu[4];
    G2DRect  native;
    uint32_t cpu_count;
    bool     opaque_base;
};

static bool sheet_snapshot_eligible_locked(const SHEET *st)
{
    return !((g_cursor_separate || g_cursor_hidden) && st == mouse_ct_sheet_img) && is_valid_sheet_buffer(st->buffer);
}

static SheetCaptureRects sheet_capture_rects(const SHEET *st, const WindowGpuLayer *layer, const G2DRect &damage)
{
    SheetCaptureRects capture{};
    if (layer)
        capture.native = g2d_damage_intersection(
            {st->bx + layer->x, st->by + layer->y, layer->source.width, layer->source.height}, damage);
    // A retained opaque client overwrites the entire dirty rectangle, including
    // its own CPU backing. A recoverable image can disappear during readback
    // and must still have a complete background underneath it.
    if (layer && layer->image && !layer->preserve_alpha && !layer->recover_on_loss &&
        capture.native.width && capture.native.width == damage.width && capture.native.height == damage.height)
    {
        capture.opaque_base = true;
        return capture;
    }
    const auto visible = g2d_damage_intersection({st->bx, st->by, st->width, st->height}, damage);
    if (!visible.width) return capture;
    const auto replaced = g2d_damage_intersection(visible, capture.native);
    if (layer && layer->preserve_alpha && replaced.width && st != dock_ct_sheet)
    {
        // The retained image supplies all of this client's pixels, including
        // transparency. Capture only the CPU border and any uncovered client.
        gpu::rectangle_strips(visible, replaced, capture.cpu);
        capture.cpu_count = 4;
    }
    else
    {
        capture.cpu[0] = visible;
        capture.cpu_count = 1;
    }
    return capture;
}

static G2DRect snapshot_damage_rect(int x1, int y1, int x2, int y2)
{
    if (x1 >= x2 || y1 >= y2) return {};
    return {x1, y1, uint32_t(int64_t(x2) - x1), uint32_t(int64_t(y2) - y1)};
}

// A single opaque image needs no CPU snapshot. Hold the sheet manager lock
// from selection through retain so geometry and registry membership cannot
// change. An in-progress window transaction can have several metadata commits,
// so leave it to the normal gated path. A later writer cannot publish a new
// layer or geometry until we have finished taking this independent reference.
static bool capture_opaque_gpu_snapshot(SHEET_INFO *sht, const G2DRect &damage, compose_entry *entry)
{
    lock_sheet_manager();
    SHEET *top = nullptr;
    if (!window_transaction_active())
    {
        for (SHEET *st = sht->start; st; st = st->next)
        {
            if (!sheet_snapshot_eligible_locked(st)) continue;
            const auto capture = sheet_capture_rects(st, window_gpu_layer_locked(st), damage);
            if (capture.opaque_base) top = st;
            else if (capture.native.width || capture.cpu_count) top = nullptr;
        }
    }
    WindowGpuLayer layer{};
    const bool captured = top && window_gpu_snapshot_locked(top, &layer);
    if (captured)
    {
        const int bx = top->bx + layer.x, by = top->by + layer.y;
        *entry = {bx, by, layer.source.width, layer.source.height, top->type, damage.x - bx, damage.y - by,
                  int(damage.width), int(damage.height), nullptr, false, {}, layer};
    }
    unlock_sheet_manager();
    return captured;
}

static bool calculate_sheet_snapshot_size(SHEET_INFO *sht, int bex1, int bey1, int bex2, int bey2,
                                          size_t *entry_count, size_t *pixel_bytes, uint64_t *generation)
{
    if (sht == NULL || entry_count == NULL || pixel_bytes == NULL || generation == NULL) return false;

    *entry_count = 0;
    *pixel_bytes = 0;
    const G2DRect damage = snapshot_damage_rect(bex1, bey1, bex2, bey2);

    lock_sheet_manager();
    *generation = __atomic_load_n(&g_sheet_generation, __ATOMIC_ACQUIRE);

    for (SHEET *st = sht->start; st != NULL; st = st->next)
    {
        if (!sheet_snapshot_eligible_locked(st)) continue;
        const auto capture = sheet_capture_rects(st, window_gpu_layer_locked(st), damage);
        if (capture.opaque_base)
        {
            *entry_count = 0;
            *pixel_bytes = 0;
        }
        for (uint32_t i = 0; i <= capture.cpu_count; ++i)
        {
            const bool native = i == capture.cpu_count;
            const auto &rect = native ? capture.native : capture.cpu[i];
            if (!rect.width || !rect.height) continue;
            size_t copy_pixels, copy_bytes;
            if (!checked_size_add(*entry_count, 1, entry_count) ||
                (!native && (!checked_size_mul(rect.width, rect.height, &copy_pixels) ||
                             !checked_size_mul(copy_pixels, sizeof(SHEET_BUFFER), &copy_bytes) ||
                             !checked_size_add(*pixel_bytes, copy_bytes, pixel_bytes))))
            {
                unlock_sheet_manager();
                return false;
            }
        }
    }

    unlock_sheet_manager();
    return true;
}

static constexpr size_t SHEET_SNAPSHOT_LOCK_BYTES = 64 * 1024;

static bool capture_sheet_snapshot_chunk(SHEET_INFO *sht, const G2DRect &damage, uint64_t expected_generation,
                                         size_t first_sheet, size_t ordinal, compose_entry *entry, SHEET_BUFFER *pixels,
                                         size_t pixel_capacity, size_t *copied_pixels, size_t *entry_bytes)
{
    lock_sheet_manager();
    // Check before touching the list: a previous chunk may have been followed
    // by deletion, buffer replacement, or reordering. Only scalar ordinals and
    // offsets survive between chunks; source pointers never leave this lock.
    if (__atomic_load_n(&g_sheet_generation, __ATOMIC_ACQUIRE) != expected_generation)
    {
        unlock_sheet_manager();
        return false;
    }

    size_t eligible_index = 0;
    SHEET *start = sht->start;
    for (size_t i = 0; i < first_sheet && start; ++i) start = start->next;
    for (SHEET *st = start; st != NULL; st = st->next)
    {
        if (!sheet_snapshot_eligible_locked(st)) continue;
        const auto *layer = window_gpu_layer_locked(st);
        const auto capture = sheet_capture_rects(st, layer, damage);
        for (uint32_t i = 0; i <= capture.cpu_count; ++i)
        {
            const bool native = i == capture.cpu_count;
            const auto &rect = native ? capture.native : capture.cpu[i];
            if (!rect.width || !rect.height || eligible_index++ != ordinal) continue;

            const int bx = st->bx + (native ? layer->x : 0), by = st->by + (native ? layer->y : 0);
            const int copy_x = rect.x - bx, copy_y = rect.y - by;
            const int copy_width = int(rect.width), copy_height = int(rect.height);
            *entry = {bx, by, native ? layer->source.width : st->width, native ? layer->source.height : st->height,
                      st->type, copy_x, copy_y, copy_width, copy_height,
                      native ? nullptr : pixels, !native && st == dock_ct_sheet, {}, {}};
            if (native)
            {
                const bool retained = window_gpu_snapshot_locked(st, &entry->gpu);
                *entry_bytes = 0;
                unlock_sheet_manager();
                return retained;
            }

            size_t copy_pixels, copy_bytes;
            if (!pixels || !checked_size_mul(rect.width, rect.height, &copy_pixels) ||
                !checked_size_mul(copy_pixels, sizeof(SHEET_BUFFER), &copy_bytes) ||
                copy_bytes > pixel_capacity || *copied_pixels >= copy_pixels)
            {
                unlock_sheet_manager();
                return false;
            }

            *entry_bytes = copy_bytes;
            size_t offset = *copied_pixels;
            size_t budget = SHEET_SNAPSHOT_LOCK_BYTES / sizeof(SHEET_BUFFER);
            SHEET_BUFFER *source = (SHEET_BUFFER *)st->buffer;
            // Dock highlights can draw into the captured area later, so the
            // Dock keeps its transparent CPU client rectangle for that pass.
            const auto *dock_gpu = entry->is_dock && layer && layer->preserve_alpha ? layer : nullptr;
            while (offset < copy_pixels && budget != 0)
            {
                size_t row = offset / (size_t)copy_width;
                size_t column = offset % (size_t)copy_width;
                size_t count = (size_t)copy_width - column;
                if (count > copy_pixels - offset) count = copy_pixels - offset;
                if (count > budget) count = budget;
                memcpy(pixels + offset,
                       source + ((size_t)copy_y + row) * st->width + (size_t)copy_x + column,
                       count * sizeof(SHEET_BUFFER));
                if (dock_gpu && int64_t(copy_y + row) >= dock_gpu->y &&
                    int64_t(copy_y + row) < int64_t(dock_gpu->y) + dock_gpu->source.height)
                {
                    // The retained native image replaces these CPU client
                    // pixels. Zero this snapshot only, so translucent content
                    // is blended once instead of over the stale old client.
                    const int64_t first = int64_t(copy_x + column);
                    const int64_t left = first > dock_gpu->x ? first : dock_gpu->x;
                    const int64_t edge = int64_t(dock_gpu->x) + dock_gpu->source.width;
                    const int64_t right = first + int64_t(count) < edge ? first + int64_t(count) : edge;
                    if (right > left)
                        memset(pixels + offset + size_t(left - first), 0,
                               size_t(right - left) * sizeof(SHEET_BUFFER));
                }
                offset += count;
                budget -= count;
            }
            *copied_pixels = offset;
            unlock_sheet_manager();
            return true;
        }
    }
    unlock_sheet_manager();
    return false;
}

static bool capture_sheet_snapshot(SHEET_INFO *sht, int bex1, int bey1, int bex2, int bey2,
                                   uint64_t expected_generation, compose_entry *entries, size_t expected_entries,
                                   SHEET_BUFFER *pixels, size_t expected_pixel_bytes, size_t *captured_entries)
{
    if (sht == NULL || captured_entries == NULL) return false;
    *captured_entries = 0;
    if ((expected_entries && !entries) || (expected_pixel_bytes && !pixels) ||
        expected_pixel_bytes % sizeof(SHEET_BUFFER) != 0)
        return false;

    // Resolve the topmost opaque base once per capture. Only a list ordinal
    // survives unlocking. Every chunk rechecks the generation before using it.
    const G2DRect damage = snapshot_damage_rect(bex1, bey1, bex2, bey2);
    size_t first_sheet = 0, position = 0;
    lock_sheet_manager();
    if (__atomic_load_n(&g_sheet_generation, __ATOMIC_ACQUIRE) != expected_generation)
    {
        unlock_sheet_manager();
        return false;
    }
    for (SHEET *st = sht->start; st; st = st->next, ++position)
    {
        if (!sheet_snapshot_eligible_locked(st)) continue;
        const auto *layer = window_gpu_layer_locked(st);
        if (layer && sheet_capture_rects(st, layer, damage).opaque_base) first_sheet = position;
    }
    unlock_sheet_manager();

    // Transactional writers commit their pixels and generation under the same
    // manager lock (EndPaint, native controls, resize, dock). Legacy drawing
    // that already writes without that lock remains nontransactional; this
    // snapshot does not add an atomic-frame guarantee for those old writers.
    size_t pixel_offset = 0;
    for (size_t index = 0; index < expected_entries; ++index)
    {
        size_t copied_pixels = 0, entry_bytes = 0;
        do
        {
            if (!capture_sheet_snapshot_chunk(sht, damage, expected_generation, first_sheet, index,
                                              &entries[index], pixels ? pixels + pixel_offset / sizeof(SHEET_BUFFER)
                                                                      : nullptr,
                                              expected_pixel_bytes - pixel_offset, &copied_pixels, &entry_bytes))
                return false;
        } while (copied_pixels < entry_bytes / sizeof(SHEET_BUFFER));
        pixel_offset += entry_bytes;
    }

    // Validate the entire private capture before composition or presentation.
    // A failed attempt leaves only disposable scratch bytes; the caller retries
    // and never combines chunks from different published generations.
    size_t final_entries, final_bytes;
    uint64_t final_generation;
    if (!calculate_sheet_snapshot_size(sht, bex1, bey1, bex2, bey2,
                                       &final_entries, &final_bytes, &final_generation) ||
        final_generation != expected_generation || final_entries != expected_entries ||
        final_bytes != expected_pixel_bytes || pixel_offset != expected_pixel_bytes)
        return false;

    *captured_entries = expected_entries;
    return true;
}

enum class SheetComposePhase
{
    Begin,
    Fill,
    Layers,
    Peek,
    Finish
};

enum class SheetFrameComposePath : uint8_t
{
    Cpu,
    ManagedSync,
    ManagedAsync,
    DirectGpu
};

struct SheetFrameDiagnostics
{
    uint64_t started_ns, first_request_ns, last_request_ns;
    uint64_t compose_ns, publish_ns, present_ns, direct_api_ns, damage_pixels_sum;
    uint64_t compose_batches;
    uint32_t requests, damage_rects;
    uint32_t selected_cpu, selected_managed_sync, selected_managed_async, selected_direct_gpu;
    uint32_t ready_rects, published_rects, present_calls, direct_api_ok_rects;
    uint32_t direct_presents;
    uint32_t resumes, frame_cpu_yields, compose_cpu_yields, non_cpu_yields;
    uint32_t fallbacks, compose_failures, publish_failures;
    int32_t fallback_first_status, fallback_last_status, compose_last_status, publish_last_status;
    bool all_output_steps_ok;
};

struct SheetFrameContinuation
{
    SHEET_INFO     *sht;
    SheetDamageRect rects[SHEET_DAMAGE_QUEUE_CAPACITY];
    SheetDamageRect published[SHEET_DAMAGE_QUEUE_CAPACITY];
    bool            ready[SHEET_DAMAGE_QUEUE_CAPACITY];
    bool            direct[SHEET_DAMAGE_QUEUE_CAPACITY];
    G2DSurface     *gpu_output;
    G2DDamage       gpu_damage;
    uint64_t        compose_batches_at_start, compose_gpu_at_start, compose_cpu_at_start;
    SheetPaintTrace paint;
    int             count, next;
    bool            active, resume, grouped_gpu, device_peek;
    gpu::FrameTime  timing;
    SheetFrameDiagnostics diagnostics;
};
static SheetFrameContinuation g_sheet_frame;

struct SheetComposeContinuation
{
    uint64_t          started_ns;
    GraphicsPerfStamp performance;
    SheetDamageRect   composed_rect;
    size_t            entry_count, next_entry;
    gpu::OcclusionGrid::Cursor layer_cursor;
    int               peek_x, peek_y;
    uint64_t          direct_api_ns;
    G2DSurface       *ready_gpu;
    SheetComposePhase phase;
    SheetFrameComposePath initial_path;
    G2DStatus         outcome;
    bool              active, managed, asynchronous, need_peek, cpu_pending, direct_gpu, retained_gpu, direct_ready;
    bool              waiting_gpu_scene, device_peek, full_gpu, opaque_gpu_snapshot;
};
static SheetComposeContinuation g_sheet_compose;
static bool g_sheet_frame_cpu_pending;

static uint64_t sheet_elapsed_ns(uint64_t start, uint64_t end)
{
    return end >= start ? end - start : 0;
}

static void sheet_frame_record_path(SheetFrameComposePath path)
{
    if (!g_sheet_frame.active) return;
    switch (path)
    {
    case SheetFrameComposePath::Cpu: ++g_sheet_frame.diagnostics.selected_cpu; break;
    case SheetFrameComposePath::ManagedSync: ++g_sheet_frame.diagnostics.selected_managed_sync; break;
    case SheetFrameComposePath::ManagedAsync: ++g_sheet_frame.diagnostics.selected_managed_async; break;
    case SheetFrameComposePath::DirectGpu: ++g_sheet_frame.diagnostics.selected_direct_gpu; break;
    }
}

static void sheet_frame_emit_diagnostics(const SheetFrameDiagnostics &sample, uint64_t sequence,
                                         uint64_t wall_ns, uint64_t completed_ns)
{
    const uint64_t request_queue_ns = sheet_elapsed_ns(sample.first_request_ns, sample.started_ns);
    const uint64_t request_span_ns = sheet_elapsed_ns(sample.first_request_ns, sample.last_request_ns);
    // This is request-to-frame-completion latency. The framebuffer/device API
    // may still buffer or scan out the frame after this point.
    const uint64_t request_to_frame_done_ns = sheet_elapsed_ns(sample.first_request_ns, completed_ns);
    // Include queue and frame-pacing delay so slow local input is observable.
    if (request_to_frame_done_ns < 8000000ULL && (sequence & 63) != 0) return;
    graphics_diagnostics_printf(
        "sheet frame: seq=%llu requests=%u request_span_us=%llu queue_us=%llu request_to_frame_done_us=%llu "
        "wall_us=%llu compose_us=%llu publish_us=%llu present_call_us=%llu direct_api_us=%llu "
        "rects=%u damage_px_sum=%llu selected_cpu=%u selected_managed_sync=%u "
        "selected_managed_async=%u selected_direct_gpu=%u ready=%u published=%u present_calls=%u "
        "direct_api_ok=%u direct_presents=%u compose_batches=%llu resume=%u "
        "yield_frame_cpu=%u yield_compose_cpu=%u yield_non_cpu=%u "
        "fallback=%u fallback_status=%d:%d compose_fail=%u compose_status=%d publish_fail=%u "
        "publish_status=%d all_output_steps_ok=%u\n",
        (unsigned long long)sequence, sample.requests,
        (unsigned long long)(request_span_ns / 1000), (unsigned long long)(request_queue_ns / 1000),
        (unsigned long long)(request_to_frame_done_ns / 1000), (unsigned long long)(wall_ns / 1000),
        (unsigned long long)(sample.compose_ns / 1000), (unsigned long long)(sample.publish_ns / 1000),
        (unsigned long long)(sample.present_ns / 1000), (unsigned long long)(sample.direct_api_ns / 1000),
        sample.damage_rects, (unsigned long long)sample.damage_pixels_sum, sample.selected_cpu,
        sample.selected_managed_sync, sample.selected_managed_async, sample.selected_direct_gpu,
        sample.ready_rects, sample.published_rects, sample.present_calls, sample.direct_api_ok_rects,
        sample.direct_presents, (unsigned long long)sample.compose_batches, sample.resumes,
        sample.frame_cpu_yields, sample.compose_cpu_yields,
        sample.non_cpu_yields, sample.fallbacks,
        sample.fallback_first_status, sample.fallback_last_status, sample.compose_failures,
        sample.compose_last_status, sample.publish_failures, sample.publish_last_status,
        sample.all_output_steps_ok ? 1U : 0U);
}

bool sheet_cpu_work_pending()
{
    return g_sheet_frame_cpu_pending || (g_sheet_compose.active && g_sheet_compose.cpu_pending);
}

bool sheet_gpu_work_pending()
{
    // A grouped frame can still await its render or present fence after the
    // last rectangle released its individual composition continuation.
    if (!g_sheet_frame.active || sheet_cpu_work_pending()) return false;
    return g_sheet_frame.grouped_gpu ||
           (g_sheet_compose.active && (g_sheet_compose.direct_gpu || g_sheet_compose.waiting_gpu_scene));
}

bool sheet_full_scene_pending()
{
    const auto &frame = g_sheet_frame;
    if (!frame.active || frame.count != 1) return false;
    const auto &area = frame.rects[0];
    return area.x1 == 0 && area.y1 == 0 && area.x2 == int(frame.sht->scrx) && area.y2 == int(frame.sht->scry);
}

static bool sheet_publish_composed_rect(SHEET_INFO *sht, const SheetDamageRect &rect,
                                        G2DStatus *result_status = nullptr)
{
    GraphicsPerfScope performance(GFXPERF_PUBLISH);
    G2DSurfaceView composed{}, output{};
    G2DStatus status = g2d_view_init_packed(&composed, sht->temp_buffer, sht->scrx, sht->scry,
                                            G2D_RGBA8888, G2D_ACCESS_READ);
    if (status != G2D_OK)
    {
        if (result_status) *result_status = status;
        return false;
    }
    uint8_t             *frame_buffer = fbdev_ready() ? fbdev_kernel_framebuffer() : (uint8_t *)sht->fbc->frame_buffer;
    const bool           rgb          = sht->fbc->pixel_format == PixelFormat::kRGBR;
    const G2DSurfaceDesc output_desc{sht->scrx, sht->scry, uint64_t(sht->fbc->pixels_per_scan_line) * 4,
                                     rgb ? G2D_RGBA8888 : G2D_BGRA8888, G2D_ALPHA_OPAQUE};
    const G2DRect        damage{rect.x1, rect.y1, uint32_t(rect.x2 - rect.x1), uint32_t(rect.y2 - rect.y1)};
    status = g2d_surface_wrap(&output, &output_desc, frame_buffer, output_desc.stride_bytes * output_desc.height,
                              G2D_ACCESS_WRITE);
    if (status == G2D_OK)
    {
        status = gpu::publish_rgba_pixels(output, composed, damage);
        if (status == G2D_UNSUPPORTED)
            status = g2d_blit(&output, rect.x1, rect.y1, &composed, &damage,
                               rgb ? G2D_COPY_RGBA : G2D_COPY_RGB_ZERO_ALPHA, 0);
    }
    const bool result = status == G2D_OK;
    if (result_status) *result_status = status;
    performance.finish(result, result ? uint64_t(damage.width) * damage.height * 4 : 0);
    return result;
}

static void sheet_announce_device_peek(const G2DRect &damage)
{
    static bool announced;
    if (announced) return;
    announced = true;
    graphics_diagnostics_printf("gpu desktop: native Peek mask presented damage=%ux%u\n", damage.width, damage.height);
}

static bool refresh_part_sheet_compose(SHEET_INFO *sht, int bex1, int bey1, int bex2, int bey2, bool resume = false,
                                       bool defer_publish = false)
{
    auto &frame = g_sheet_frame;
    SheetIsRefreshing = true;
    if (resume && g_sheet_compose.waiting_gpu_scene)
    {
        if (graphics_gpu_composed_scene_state() == GraphicsGpuComposedSceneState::Busy) return false;
        const SheetDamageRect pending = g_sheet_compose.composed_rect;
        g_sheet_compose = {};
        bex1 = pending.x1;
        bey1 = pending.y1;
        bex2 = pending.x2;
        bey2 = pending.y2;
        resume = false;
    }
    if (!resume)
    {
        release_compose_images();
        const bool full_request = bex1 == 0 && bey1 == 0 && bex2 == int(sht->scrx) && bey2 == int(sht->scry);
        bool retained_gpu = false;
        if (g_sheet_cpu_resync_needed && !full_request && graphics_gpu_is_worker() && g2d_driver_capabilities())
        {
            const auto scene = graphics_gpu_composed_scene_state();
            if (scene == GraphicsGpuComposedSceneState::Busy)
            {
                g_sheet_compose = {};
                g_sheet_compose.started_ns = nanoTime();
                g_sheet_compose.composed_rect = {bex1, bey1, bex2, bey2};
                g_sheet_compose.waiting_gpu_scene = true;
                g_sheet_compose.active = true;
                return false;
            }
            retained_gpu = scene == GraphicsGpuComposedSceneState::Ready;
        }
        if (g_sheet_cpu_resync_needed && !retained_gpu)
        {
            if (defer_publish && frame.grouped_gpu)
            {
                g_sheet_compose = {};
                g_sheet_compose.outcome = G2D_DEVICE_LOST;
                SheetIsRefreshing = false;
                return false;
            }
            bex1 = 0;
            bey1 = 0;
            bex2 = int(sht->scrx);
            bey2 = int(sht->scry);
        }
        g_sheet_compose                  = {};
        g_sheet_compose.started_ns       = nanoTime();
        g_sheet_compose.outcome          = G2D_OK;
        g_sheet_compose.composed_rect    = {bex1, bey1, bex2, bey2};
        g_sheet_compose.full_gpu         = full_request && graphics_gpu_begin_full_composition();
        g_sheet_compose.performance      = graphics_perf_begin(GFXPERF_COMPOSE);
        GraphicsPerfScope snapshot_performance(GFXPERF_SNAPSHOT);
        compose_entry *entries           = NULL;
        size_t         entry_count       = 0;
        size_t         snapshot_bytes    = 0;
        bool           snapshot_ready    = false;
        constexpr int  kSnapshotAttempts = 3;

        if (retained_gpu && g_compose_entry_capacity &&
            capture_opaque_gpu_snapshot(sht, snapshot_damage_rect(bex1, bey1, bex2, bey2), g_compose_entries))
        {
            entries        = g_compose_entries;
            entry_count    = 1;
            snapshot_ready = true;
            g_sheet_compose.opaque_gpu_snapshot = true;
        }
        else
        {
            // A complete capture must finish even while another CPU continuously
            // publishes EndPaint frames. This lifetime gate is a preemptible,
            // recursive owner gate, not a spin lock; every pixel chunk below still
            // restores IRQs. Release it before composition/presentation.
            WindowLifetimeGuard snapshot_lifetime;
            for (int attempt = 0; attempt < kSnapshotAttempts && !snapshot_ready; attempt++)
            {
                release_compose_images();
                size_t   planned_entries     = 0;
                size_t   planned_pixel_bytes = 0;
                uint64_t generation          = 0;
                if (!calculate_sheet_snapshot_size(sht, bex1, bey1, bex2, bey2, &planned_entries, &planned_pixel_bytes,
                                                   &generation))
                {
                    try_write_serial_fmt("Sheet snapshot size calculation overflowed.\n");
                    break;
                }

                if (!reserve_compose_storage(planned_entries, planned_pixel_bytes))
                {
                    try_write_serial_fmt("Sheet snapshot allocation failed.\n");
                    break;
                }

                size_t captured_entries = 0;
                if (capture_sheet_snapshot(sht, bex1, bey1, bex2, bey2, generation, g_compose_entries, planned_entries,
                                           g_compose_pixels, planned_pixel_bytes, &captured_entries))
                {
                    entries        = g_compose_entries;
                    entry_count    = captured_entries;
                    snapshot_bytes = planned_pixel_bytes;
                    snapshot_ready = true;
                }
            }
        }

        if (!snapshot_ready)
        {
            if (g_sheet_compose.full_gpu) graphics_gpu_end_full_composition();
            release_compose_images();
            graphics_perf_end(GFXPERF_COMPOSE, g_sheet_compose.performance, 0, false);
            try_write_serial_fmt("Sheet snapshot was invalidated before capture.\n");
            g_sheet_compose.outcome = G2D_INVALID;
            SheetIsRefreshing = false;
            refresh_part_sheet(sht, bex1, bey1, bex2, bey2);
            return false;
        }
        snapshot_performance.finish(true, snapshot_bytes);

        // The private capture is retained across PENDING. No live SHEET pointer
        // reaches the command recorder, and a new rectangle cannot reuse these
        // addresses while the current continuation is still active.
        for (size_t i = 0; i < entry_count; ++i)
            if (entries[i].is_dock)
                graphics_highlight_compose(entries[i].buffer, entries[i].bx + entries[i].copy_x,
                                           entries[i].by + entries[i].copy_y, entries[i].copy_width,
                                           entries[i].copy_height);
        for (size_t i = 0; i < entry_count; ++i)
        {
            auto &entry = entries[i];
            if (entry.gpu.image)
            {
                entry.alpha_bounds = {0, 0, uint32_t(entry.copy_width), uint32_t(entry.copy_height)};
                continue;
            }
            G2DSurfaceView view{};
            if (g2d_view_init_packed(&view, entry.buffer, entry.copy_width, entry.copy_height,
                                     G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK)
                entry.alpha_bounds = gpu::sheet_alpha_bounds(view);
        }
        g_sheet_compose.entry_count  = entry_count;
        const uint64_t damage_pixels = uint64_t(bex2 - bex1) * uint64_t(bey2 - bey1);
        g_sheet_compose.managed      = graphics_gpu_is_worker() && g2d_driver_capabilities() &&
                                       (g_sheet_compose.full_gpu || retained_gpu ||
                                        !graphics_gpu_prefer_cpu_compose(damage_pixels));
        g_sheet_compose.retained_gpu = retained_gpu;
        g_sheet_compose.direct_gpu   = g_sheet_compose.managed &&
                                     (g_sheet_compose.full_gpu || graphics_gpu_can_present_composed()) &&
                                     (full_request || retained_gpu) && bex1 >= 0 && bey1 >= 0 &&
                                     bex2 <= int(sht->scrx) && bey2 <= int(sht->scry);
        g_sheet_compose.device_peek = g_sheet_compose.direct_gpu && sht->foxland.enabled &&
                                     sht->foxland.fl_peek_buffer && graphics_gpu_peek_mask_enabled();
        // Even a single region updates the displayed scene in place. Reserve
        // publication through its render fence so the display worker cannot
        // publish it early or consume an unrelated CPU framebuffer update.
        if (defer_publish && frame.next == 0 && g_sheet_compose.direct_gpu && retained_gpu &&
            frame.count <= int(G2D_DISPLAY_MAX_REGIONS))
            frame.grouped_gpu = graphics_gpu_begin_composed_update();
        // A direct frame may render into the previous surface. Do not expose
        // those pixels as a successful presentation if rendering/present fails.
        if (g_sheet_compose.direct_gpu && !g_sheet_compose.full_gpu && (!frame.grouped_gpu || frame.next == 0))
            sheet_set_presented_gpu(nullptr);
        prepare_sheet_occlusion({bex1, bey1, uint32_t(bex2 - bex1), uint32_t(bey2 - bey1)}, entry_count,
                                 g_sheet_compose.managed);
        g_sheet_compose.asynchronous = g_sheet_compose.managed && (defer_publish || g_sheet_compose.direct_gpu);
        g_sheet_compose.initial_path = g_sheet_compose.direct_gpu ? SheetFrameComposePath::DirectGpu
                                         : g_sheet_compose.asynchronous ? SheetFrameComposePath::ManagedAsync
                                         : g_sheet_compose.managed ? SheetFrameComposePath::ManagedSync
                                                                   : SheetFrameComposePath::Cpu;
        g_sheet_compose.direct_api_ns = 0;
        sheet_frame_record_path(g_sheet_compose.initial_path);
        g_sheet_compose.active       = true;
        g_sheet_compose.phase        = SheetComposePhase::Begin;
    }

    // A resync may expand the caller's damage. Keep that same capture/fill/
    // checkpoint range across every asynchronous continuation.
    bex1 = g_sheet_compose.composed_rect.x1;
    bey1 = g_sheet_compose.composed_rect.y1;
    bex2 = g_sheet_compose.composed_rect.x2;
    bey2 = g_sheet_compose.composed_rect.y2;
    G2DSurfaceView composed{};
    const G2DRect  damage{bex1, bey1, uint32_t(bex2 - bex1), uint32_t(bey2 - bey1)};
    const G2DStatus composed_status = g2d_view_init_packed(
        &composed, sht->temp_buffer, sht->scrx, sht->scry, G2D_RGBA8888, G2D_ACCESS_READ_WRITE);
    if (composed_status != G2D_OK)
    {
        if (g_sheet_compose.full_gpu) graphics_gpu_end_full_composition();
        if (g_sheet_compose.ready_gpu)
        {
            g2d_surface_release(g_sheet_compose.ready_gpu);
            g_sheet_compose.ready_gpu = nullptr;
            graphics_gpu_invalidate_composed_scene();
        }
        g_sheet_compose.outcome = composed_status;
        g_sheet_compose.active = false;
        release_compose_images();
        graphics_perf_end(GFXPERF_COMPOSE, g_sheet_compose.performance, 0, false);
        SheetIsRefreshing = false;
        refresh_part_sheet(sht, bex1, bey1, bex2, bey2);
        return false;
    }
    uint8_t   *temp_peek_sign  = sht->foxland.peek_sign;
    const bool foxland_enabled = sht->foxland.enabled && temp_peek_sign && sht->foxland.fl_peek_buffer;
    const bool grouped_gpu = defer_publish && frame.grouped_gpu;
    g_sheet_compose.cpu_pending = false;
    const uint64_t record_started = nanoTime();
    auto       advance         = [&]() -> G2DStatus {
        G2DStatus status;
        constexpr G2DColor background{};
        const bool cpu_peek = foxland_enabled && !g_sheet_compose.device_peek;
        if (g_sheet_compose.phase == SheetComposePhase::Begin)
        {
            if (!g_sheet_compose.managed || cpu_peek)
            {
                // The CPU compositor and legacy Peek mask need actual alpha.
                status = materialize_compose_images(g_sheet_compose.entry_count, g_sheet_compose.managed);
                if (status != G2D_OK) return status;
            }
            const bool copy_groups = graphics_gpu_prefer_copy_groups();
            if (grouped_gpu && frame.next != 0)
            {
                g_managed_compositor.next_source_capture();
                status = G2D_OK;
            }
            else if (!g_sheet_compose.managed)
                status = G2D_OK;
            else if (!g_sheet_compose.asynchronous)
                status = g_managed_compositor.begin(sht->scrx, sht->scry, copy_groups);
            else if (!g_sheet_compose.direct_gpu)
                status = g_managed_compositor.begin_async(sht->scrx, sht->scry, copy_groups);
            else if (!g_sheet_compose.retained_gpu)
                status = g_managed_compositor.begin_gpu_async(sht->scrx, sht->scry,
                                                               graphics_gpu_composed_format(),
                                                               g_sheet_compose.full_gpu ? &background : nullptr);
            else
            {
                G2DSurface *target = graphics_gpu_retain_composed_scene();
                if (!target)
                    status = G2D_BUSY;
                else
                {
                    status = g_managed_compositor.begin_gpu_target_async(
                        sht->scrx, sht->scry, graphics_gpu_composed_format(), target);
                    g2d_surface_release(target);
                }
            }
            if (status != G2D_OK) return status;
            g_sheet_compose.phase = SheetComposePhase::Fill;
        }
        if (g_sheet_compose.phase == SheetComposePhase::Fill)
        {
            status = G2D_OK;
            if (!g_sheet_compose.managed)
                status = g2d_fill_rect(&composed, &damage, background);
            // The retained opaque client replaces every damaged pixel. An
            // extra clear also forces a fenced palette upload on VirGL.
            else if (!g_sheet_compose.full_gpu && !(g_sheet_compose.direct_gpu && g_sheet_compose.opaque_gpu_snapshot))
                status = g_managed_compositor.fill(damage, background);
            if (status != G2D_OK) return status;
            if (!g_sheet_compose.managed) graphics_perf_commands(g_sheet_compose.performance, 0, 1);
            g_sheet_compose.need_peek = false;
            if (cpu_peek)
                for (int y = bey1; y < bey2; ++y)
                    memset(temp_peek_sign + size_t(y) * sht->scrx + bex1, 0, size_t(bex2 - bex1));
            g_sheet_compose.phase = SheetComposePhase::Layers;
        }
        if (g_sheet_compose.phase == SheetComposePhase::Layers)
        {
            for (; g_sheet_compose.next_entry < g_sheet_compose.entry_count; ++g_sheet_compose.next_entry)
            {
                const compose_entry &entry = g_compose_entries[g_sheet_compose.next_entry];
                // Capture bounds already intersect the damage. Transparent
                // margins neither alter sheet pixels nor contribute to Peek;
                // do not materialize GPU sources for those invisible spans.
                const int vx0 = entry.bx + entry.copy_x + entry.alpha_bounds.x;
                const int vy0 = entry.by + entry.copy_y + entry.alpha_bounds.y;
                const int vx1 = vx0 + int(entry.alpha_bounds.width);
                const int vy1 = vy0 + int(entry.alpha_bounds.height);
                if (vx0 >= vx1 || vy0 >= vy1) continue;
                const G2DRect  area{vx0 - (entry.bx + entry.copy_x), vy0 - (entry.by + entry.copy_y),
                                   uint32_t(vx1 - vx0), uint32_t(vy1 - vy0)};
                // A fixed translucent layer blends over the existing mask
                // without marking any additional pixels. Opaque pixels clear it.
                const uint32_t blend = g_sheet_compose.device_peek && entry.type != FixedSheetType
                    ? G2D_BLEND_LEGACY_SHEET_MASK : G2D_BLEND_LEGACY_SHEET;
                auto next = g_sheet_compose.layer_cursor;
                G2DRect visible{};
                while (g_sheet_occlusion.next({vx0, vy0, uint32_t(vx1 - vx0), uint32_t(vy1 - vy0)},
                                               uint32_t(g_sheet_compose.next_entry + 1), next, visible))
                {
                    if (entry.gpu.image && g_sheet_compose.managed)
                    {
                        const G2DRect source{entry.gpu.source.x + entry.copy_x + visible.x - vx0,
                                             entry.gpu.source.y + entry.copy_y + visible.y - vy0,
                                             visible.width, visible.height};
                        G2DSurface *surface = gfx_retained_image_surface(entry.gpu.image);
                        status = entry.gpu.preserve_alpha
                            ? g_managed_compositor.composite_surface(visible.x, visible.y, surface, source, blend)
                            : g_managed_compositor.copy_surface(visible.x, visible.y, surface, source,
                                                               g_sheet_compose.device_peek);
                        if (status != G2D_OK) return status;
                        g_sheet_compose.layer_cursor = next;
                        continue;
                    }
                    // Upload only visible spans; a thin exposed border must not
                    // materialize the hidden middle of a full window texture.
                    const uint64_t offset = (uint64_t(visible.y - entry.by - entry.copy_y) * entry.copy_width +
                                              visible.x - entry.bx - entry.copy_x) * sizeof(SHEET_BUFFER);
                    const uint64_t bytes = uint64_t(entry.copy_width) * entry.copy_height * sizeof(SHEET_BUFFER);
                    const G2DSurfaceDesc desc{visible.width, visible.height, uint64_t(entry.copy_width) * 4,
                                              G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
                    G2DSurfaceView source{};
                    if (g2d_surface_wrap(&source, &desc, reinterpret_cast<uint8_t *>(entry.buffer) + offset,
                                         bytes - offset, G2D_ACCESS_READ) != G2D_OK)
                        return G2D_INVALID;
                    const G2DRect local{0, 0, visible.width, visible.height};
                    status = g_sheet_compose.managed
                                 ? g_managed_compositor.composite(visible.x, visible.y, source, local, blend)
                                 : g2d_composite(&composed, visible.x, visible.y, &source, &local,
                                                 G2D_BLEND_LEGACY_SHEET);
                    if (status != G2D_OK) return status;
                    g_sheet_compose.layer_cursor = next;
                    if (!g_sheet_compose.managed) graphics_perf_commands(g_sheet_compose.performance, 0, 1);
                    if (g_sheet_compose.asynchronous && nanoTime() - record_started >= 2000000ULL)
                    {
                        // Recording/uploads can be CPU work even before the
                        // first fence exists. Retain the accepted prefix and
                        // exact occlusion cursor, then service ordered input.
                        // The worker resumes without an idle polling sleep.
                        g_sheet_compose.cpu_pending = true;
                        return G2D_PENDING;
                    }
                }
                g_sheet_compose.layer_cursor = {};
                if (!cpu_peek) continue;
                if (entry.gpu.image && !entry.gpu.preserve_alpha)
                {
                    // Native GPU clients are opaque; their retained image is
                    // never scanned for alpha or blended with the Peek image.
                    for (int y = vy0; y < vy1; ++y)
                        memset(temp_peek_sign + size_t(y) * sht->scrx + vx0, 0, size_t(vx1 - vx0));
                    continue;
                }
                for (int y = vy0; y < vy1; ++y)
                {
                    const SHEET_BUFFER *pixels = entry.buffer + size_t(area.y + y - vy0) * entry.copy_width + area.x;
                    uint8_t            *sign = temp_peek_sign + size_t(y) * sht->scrx + vx0;
                    for (int x = 0; x < vx1 - vx0; ++x)
                        if (pixels[x].a == 255)
                            sign[x] = 0;
                        else if (pixels[x].a && entry.type != FixedSheetType)
                        {
                            sign[x]                   = 1;
                            g_sheet_compose.need_peek = true;
                        }
                }
            }
            g_sheet_compose.peek_x = bex1;
            g_sheet_compose.peek_y = bey1;
            g_sheet_compose.phase  = SheetComposePhase::Peek;
        }
        if (g_sheet_compose.phase == SheetComposePhase::Peek)
        {
            const bool resolve_on_gpu = g_sheet_compose.device_peek && g_managed_compositor.peek_mask_recorded();
            const bool resolve_on_cpu = cpu_peek && g_sheet_compose.need_peek;
            G2DSurfaceView peek{};
            if (resolve_on_gpu || resolve_on_cpu)
            {
                // Borrow only this damage rectangle from the screen-sized Peek
                // image. All runs in the frame share the same cropped view, so
                // a cursor update cannot materialize/upload a full-screen source.
                const uint64_t peek_offset = (uint64_t(bey1) * sht->scrx + bex1) * sizeof(SHEET_BUFFER);
                const uint64_t peek_bytes  = uint64_t(sht->scrx) * sht->scry * sizeof(SHEET_BUFFER);
                const G2DSurfaceDesc peek_desc{damage.width, damage.height, uint64_t(sht->scrx) * 4,
                                                G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
                if (g2d_surface_wrap(&peek, &peek_desc,
                                     reinterpret_cast<uint8_t *>(sht->foxland.fl_peek_buffer) + peek_offset,
                                     peek_bytes - peek_offset, G2D_ACCESS_READ) != G2D_OK)
                    return G2D_INVALID;
            }
            if (resolve_on_gpu)
            {
                const G2DRect local{0, 0, damage.width, damage.height};
                status = g_managed_compositor.composite(bex1, bey1, peek, local, G2D_BLEND_LEGACY_PEEK_RESOLVE);
                if (status != G2D_OK) return status;
                g_sheet_compose.need_peek = true;
            }
            else if (resolve_on_cpu)
            {
                for (; g_sheet_compose.peek_y < bey2; ++g_sheet_compose.peek_y, g_sheet_compose.peek_x = bex1)
                {
                    uint8_t *sign = temp_peek_sign + size_t(g_sheet_compose.peek_y) * sht->scrx;
                    for (int &x = g_sheet_compose.peek_x; x < bex2;)
                    {
                        if (sign[x] != 1)
                        {
                            ++x;
                            continue;
                        }
                        int end = x + 1;
                        while (end < bex2 && sign[end] == 1)
                            ++end;
                        // Peek blends each marked pixel independently. Fold consecutive
                        // marked rows into one rectangle instead of issuing hundreds of
                        // one-row GPU operations and repeatedly waiting for full batches.
                        int bottom = g_sheet_compose.peek_y + 1;
                        for (; bottom < bey2; ++bottom)
                        {
                            const uint8_t *next = temp_peek_sign + size_t(bottom) * sht->scrx;
                            int            column = x;
                            while (column < end && next[column] == 1)
                                ++column;
                            if (column != end) break;
                        }
                        const G2DRect area{x - bex1, g_sheet_compose.peek_y - bey1, uint32_t(end - x),
                                           uint32_t(bottom - g_sheet_compose.peek_y)};
                        status = g_sheet_compose.managed
                                                   ? g_managed_compositor.composite(x, g_sheet_compose.peek_y, peek, area,
                                                                                    G2D_BLEND_LEGACY_PEEK)
                                                   : g2d_composite(&composed, x, g_sheet_compose.peek_y, &peek, &area,
                                                                   G2D_BLEND_LEGACY_PEEK);
                        if (status != G2D_OK) return status;
                        if (!g_sheet_compose.managed) graphics_perf_commands(g_sheet_compose.performance, 0, 1);
                        // PENDING did not record this operation. Consume all rows only
                        // after acceptance so a continuation retries the same rectangle.
                        for (int row = g_sheet_compose.peek_y; row < bottom; ++row)
                            memset(temp_peek_sign + size_t(row) * sht->scrx + x, 0, size_t(end - x));
                        x = end;
                        if (g_sheet_compose.asynchronous && nanoTime() - record_started >= 2000000ULL)
                        {
                            // Peek is CPU command recording too. A fragmented
                            // mask can otherwise run up to a whole batch before
                            // input gets another turn. Commit the consumed mask
                            // and cursor before returning; never blend it twice.
                            g_sheet_compose.cpu_pending = true;
                            return G2D_PENDING;
                        }
                    }
                }
            }
            g_sheet_compose.phase = SheetComposePhase::Finish;
        }
        if (!g_sheet_compose.managed) return G2D_OK;
        if (!g_sheet_compose.direct_gpu) return g_managed_compositor.finish(composed, damage);
        if (grouped_gpu)
        {
            // Leave these commands in the same compositor as the next region.
            // Managed source slots and retained images own their pixels.
            frame.gpu_damage.add(damage);
            frame.device_peek |= g_sheet_compose.need_peek && g_sheet_compose.device_peek;
            g_sheet_compose.direct_ready = true;
            return G2D_OK;
        }
        G2DSurface *&output = g_sheet_compose.ready_gpu;
        if (!output)
        {
            status = g_managed_compositor.finish_gpu(&output);
            if (status != G2D_OK) return status;
        }
        const uint64_t present_started = nanoTime();
        status = graphics_gpu_present_composed(output, &damage);
        g_sheet_compose.direct_api_ns += sheet_elapsed_ns(present_started, nanoTime());
        // Rendering is complete. Keep the canvas across any display retry.
        if (status == G2D_BUSY || status == G2D_PENDING) return G2D_PENDING;
        if (status == G2D_OK)
        {
            sheet_set_presented_gpu(output);
            g_sheet_cpu_resync_needed = true;
            if (g_sheet_compose.need_peek && g_sheet_compose.device_peek) sheet_announce_device_peek(damage);
        }
        g_sheet_compose.direct_ready = status == G2D_OK;
        g2d_surface_release(output);
        output = nullptr;
        return status;
    };

    G2DStatus compose_status = grouped_gpu && !g_sheet_compose.direct_gpu ? G2D_DEVICE_LOST : advance();
    if (compose_status == G2D_PENDING) return false;
    if (g_sheet_compose.full_gpu) graphics_gpu_end_full_composition();
    if (compose_status != G2D_OK && (g_sheet_compose.managed || grouped_gpu))
    {
        if (grouped_gpu || (g_sheet_compose.direct_gpu && g_sheet_compose.retained_gpu))
        {
            if (g_sheet_frame.active)
            {
                auto &diagnostics = g_sheet_frame.diagnostics;
                if (diagnostics.fallbacks++ == 0) diagnostics.fallback_first_status = int32_t(compose_status);
                diagnostics.fallback_last_status = int32_t(compose_status);
            }
            g_managed_compositor.discard();
            if (!grouped_gpu) graphics_gpu_invalidate_composed_scene();
            g_sheet_compose.outcome = compose_status;
            g_sheet_compose.active = false;
            g_sheet_cpu_resync_needed = true;
            release_compose_images();
            graphics_perf_end(GFXPERF_COMPOSE, g_sheet_compose.performance, 0, false);
            SheetIsRefreshing = false;
            if (!grouped_gpu)
                refresh_part_sheet(sht, 0, 0, int(sht->scrx), int(sht->scry));
            return false;
        }
        // Accepted GPU work owns independent storage. Replay this unchanged
        // capture on the CPU; no live window or partially completed canvas is
        // needed, and pending/quarantined DMA remains owned by its fence.
        if (g_sheet_frame.active)
        {
            auto &diagnostics = g_sheet_frame.diagnostics;
            if (diagnostics.fallbacks++ == 0) diagnostics.fallback_first_status = int32_t(compose_status);
            diagnostics.fallback_last_status = int32_t(compose_status);
        }
        g_managed_compositor.discard();
        g_sheet_compose.managed = g_sheet_compose.asynchronous = false;
        g_sheet_compose.device_peek = false;
        g_sheet_compose.next_entry                             = 0;
        g_sheet_compose.layer_cursor                           = {};
        g_sheet_occlusion                                     = {};
        g_sheet_compose.phase                                  = SheetComposePhase::Begin;
        compose_status                                         = advance();
    }
    g_sheet_compose.outcome = compose_status;
    g_sheet_compose.active = false;
    release_compose_images();
    SheetIsRefreshing      = false;
    graphics_perf_end(GFXPERF_COMPOSE, g_sheet_compose.performance,
                      compose_status == G2D_OK ? uint64_t(damage.width) * damage.height * 4 : 0,
                      compose_status == G2D_OK);
    if (compose_status != G2D_OK)
    {
        refresh_part_sheet(sht, bex1, bey1, bex2, bey2);
        return false;
    }
    if (g_sheet_compose.managed)
    {
        static bool announced = false;
        const auto stats = g_managed_compositor.stats();
        static bool transparent_announced;
        if (!transparent_announced && stats.transparent_rectangles)
        {
            transparent_announced = true;
            graphics_diagnostics_printf("GPU_TRANSPARENT_CULL frames=%llu rectangles=%llu pixels=%llu\n",
                                        (unsigned long long)stats.frames,
                                        (unsigned long long)stats.transparent_rectangles,
                                        (unsigned long long)stats.transparent_pixels);
        }
        static bool split_announced;
        if (!split_announced && stats.split_rectangles)
        {
            split_announced = true;
            graphics_diagnostics_printf("GPU_COPY_SPLIT frames=%llu rectangles=%llu copy_pixels=%llu "
                                        "blend_pixels=%llu copy_groups=%llu blend_groups=%llu\n",
                                        (unsigned long long)stats.frames, (unsigned long long)stats.split_rectangles,
                                        (unsigned long long)stats.split_copy_pixels,
                                        (unsigned long long)stats.split_blend_pixels,
                                        (unsigned long long)stats.copy_groups, (unsigned long long)stats.blend_groups);
        }
        if (!announced && stats.gpu_commands)
        {
            announced = true;
            try_write_serial_fmt("gpu desktop: composition frame=%llu device_commands=%llu cpu_commands=%llu\n",
                                 (unsigned long long)stats.frames, (unsigned long long)stats.gpu_commands,
                                 (unsigned long long)stats.cpu_commands);
        }
    }
    if (g_sheet_compose.direct_ready)
    {
        // A native result either reached display or is recorded in the frame's
        // shared command list. There is no CPU rectangle to publish.
        return true;
    }
    const SheetDamageRect rect{bex1, bey1, bex2, bey2};
    if (!defer_publish && !sheet_publish_composed_rect(sht, rect))
    {
        refresh_part_sheet(sht, bex1, bey1, bex2, bey2);
        return false;
    }
    if (!defer_publish && bex1 == 0 && bey1 == 0 && bex2 == int(sht->scrx) && bey2 == int(sht->scry))
    {
        g_sheet_cpu_resync_needed = false;
        if (g_sheet_presented_gpu) sheet_set_presented_gpu(nullptr);
    }
    uint64_t flush_start_ns = g_sheet_compose.started_ns;
    uint64_t elapsed_ns = nanoTime() - flush_start_ns;
    spin_lock(&g_sheet_damage_lock);
    g_sheet_damage_stats.flushed_rects++;
    g_sheet_damage_stats.flushed_pixels += uint64_t(bex2 - bex1) * uint64_t(bey2 - bey1);
    g_sheet_damage_stats.last_flush_ns   = elapsed_ns;
    if (elapsed_ns > g_sheet_damage_stats.max_flush_ns) g_sheet_damage_stats.max_flush_ns = elapsed_ns;
    spin_unlock(&g_sheet_damage_lock);
    return true;
}

static void enqueue_sheet_regions(SHEET_INFO *sht, const SheetDamageRect *regions, uint32_t count,
                                  SheetPaintTrace paint = {})
{
    if (!count) return;
    // Remember even small requests: several can coalesce into a full frame.
    const uint64_t requested_ns = nanoTime(); // Never read a clock under the queue spin lock.
    spin_lock(&g_sheet_damage_lock);
    if (!g_sheet_damage_queue.pending || g_sheet_damage_queue.sht != sht)
    {
        g_sheet_damage_queue.timing = {};
        g_sheet_damage_queue.paint = {};
    }
    bool full = false;
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto &region = regions[i];
        full |= region.x1 == 0 && region.y1 == 0 && region.x2 == int(sht->scrx) && region.y2 == int(sht->scry);
        sheet_damage_queue_push_locked(&g_sheet_damage_queue, sht, region.x1, region.y1, region.x2, region.y2);
    }
    g_sheet_damage_queue.timing.add(requested_ns, full);
    if (paint.session && paint.token) g_sheet_damage_queue.paint = paint;
    spin_unlock(&g_sheet_damage_lock);
}

void refresh_part_sheet(SHEET_INFO *sht, int bex1, int bey1, int bex2, int bey2)
{
    if (!allow_to_flush || !clip_refresh_region(sht, &bex1, &bey1, &bex2, &bey2)) return;
    const SheetDamageRect rect{bex1, bey1, bex2, bey2};
    enqueue_sheet_regions(sht, &rect, 1);
}

void refresh_sheet_regions(SHEET_INFO *sht, const G2DRect *regions, uint32_t count, int origin_x, int origin_y,
                           uint64_t perf_session, uint64_t paint_token)
{
    if (!allow_to_flush || !sht || !regions || count > G2D_DISPLAY_MAX_REGIONS) return;
    SheetDamageRect visible[G2D_DISPLAY_MAX_REGIONS];
    uint32_t used = 0;
    const int width = int(sht->scrx), height = int(sht->scry);
    if (width <= 0 || height <= 0) return;
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto &rect = regions[i];
        const int64_t x1 = int64_t(origin_x) + rect.x, y1 = int64_t(origin_y) + rect.y;
        const int64_t x2 = x1 + rect.width, y2 = y1 + rect.height;
        if (!rect.width || !rect.height || x2 <= 0 || y2 <= 0 || x1 >= width || y1 >= height) continue;
        visible[used++] = {x1 < 0 ? 0 : int(x1), y1 < 0 ? 0 : int(y1),
                           x2 > width ? width : int(x2), y2 > height ? height : int(y2)};
    }
    enqueue_sheet_regions(sht, visible, used, {perf_session, paint_token});
}

void refresh_sheet(SHEET_INFO *sht)
{
    refresh_part_sheet(sht, 0, 0, sht->scrx, sht->scry);
}

static int sheet_damage_queue_take_frame_locked(SHEET_INFO *sht, SheetDamageRect *rects, int max_count,
                                                gpu::FrameRequestTime *timing = nullptr, SheetPaintTrace *paint = nullptr)
{
    if (rects == NULL || max_count <= 0 || !g_sheet_damage_queue.pending ||
        g_sheet_damage_queue.sht != sht || g_sheet_damage_queue.count == 0)
    {
        return 0;
    }

    int count = g_sheet_damage_queue.count;
    if (count > max_count) count = max_count;
    for (int i = 0; i < count; ++i)
    {
        rects[i] = g_sheet_damage_queue.rects[i];
    }

    if (timing) *timing = g_sheet_damage_queue.timing;
    if (paint) *paint = g_sheet_damage_queue.paint;
    g_sheet_damage_queue.timing = {};
    g_sheet_damage_queue.paint = {};
    g_sheet_damage_queue.count = 0;
    g_sheet_damage_queue.pending = false;
    g_sheet_damage_queue.sht = NULL;
    return count;
}

static void sheet_present_frame(SHEET_INFO *sht, const SheetDamageRect *frame)
{
    if (sht == NULL || sheet_damage_rect_empty(frame)) return;
    GraphicsPerfScope performance(GFXPERF_FBDEV);

    if (fbdev_ready()) {
        fbdev_present_kernel_region((uint32_t)frame->x1, (uint32_t)frame->y1,
                                    (uint32_t)frame->x2, (uint32_t)frame->y2);
    } else {
        serial_redraw_screen_overlay_part(frame->x1, frame->y1, frame->x2, frame->y2);
    }
    performance.finish(true, uint64_t(frame->x2 - frame->x1) * (frame->y2 - frame->y1) * 4);
}

static G2DStatus sheet_finish_gpu_frame(SheetFrameContinuation &frame)
{
    G2DStatus status = G2D_INVALID;
    if (frame.next == frame.count && !frame.gpu_output)
    {
        const uint64_t started = nanoTime();
        status = g_managed_compositor.finish_gpu(&frame.gpu_output);
        frame.diagnostics.compose_ns += sheet_elapsed_ns(started, nanoTime());
        if (status == G2D_PENDING) return status;
        if (status == G2D_OK)
            frame.diagnostics.ready_rects = uint32_t(frame.count);
        else
        {
            ++frame.diagnostics.compose_failures;
            frame.diagnostics.compose_last_status = int32_t(status);
        }
    }
    if (frame.gpu_output)
    {
        const uint64_t started = nanoTime();
        status = graphics_gpu_present_composed(frame.gpu_output, frame.gpu_damage.regions, frame.gpu_damage.count);
        frame.diagnostics.direct_api_ns += sheet_elapsed_ns(started, nanoTime());
        if (status == G2D_BUSY || status == G2D_PENDING) return G2D_PENDING;
        if (status == G2D_OK)
        {
            sheet_set_presented_gpu(frame.gpu_output);
            g_sheet_cpu_resync_needed = true;
            frame.diagnostics.direct_api_ok_rects = frame.diagnostics.ready_rects;
            ++frame.diagnostics.direct_presents;
            if (frame.device_peek) sheet_announce_device_peek(frame.gpu_damage.bounds());
        }
        else
        {
            ++frame.diagnostics.publish_failures;
            frame.diagnostics.publish_last_status = int32_t(status);
        }
    }
    if (status != G2D_OK)
    {
        // Parts of the retained canvas may already have been overwritten.
        // Keep the display's last complete frame until a full rebuild.
        g_managed_compositor.discard();
        graphics_gpu_invalidate_composed_scene();
        refresh_sheet(frame.sht);
    }
    g2d_surface_release(frame.gpu_output);
    frame.gpu_output = nullptr;
    return status;
}

static void sheet_continue_frame()
{
    auto &frame = g_sheet_frame;
    g_sheet_frame_cpu_pending = false;
    const uint64_t started = nanoTime();
    while (frame.next < frame.count)
    {
        const SheetDamageRect &rect = frame.rects[frame.next];
        const uint64_t compose_started = nanoTime();
        const uint64_t direct_api_before = frame.resume ? g_sheet_compose.direct_api_ns : 0;
        if (frame.resume) ++frame.diagnostics.resumes;
        const bool             ready =
            refresh_part_sheet_compose(frame.sht, rect.x1, rect.y1, rect.x2, rect.y2, frame.resume, true);
        frame.diagnostics.compose_ns += sheet_elapsed_ns(compose_started, nanoTime());
        frame.diagnostics.direct_api_ns +=
            sheet_elapsed_ns(direct_api_before, g_sheet_compose.direct_api_ns);
        if (!ready && g_sheet_compose.active)
        {
            // Keep the exclusive capture/canvas gate, but return to the one
            // input consumer. Other flushes and screenshots cannot reuse this
            // private capture while its accepted GPU work is in flight.
            frame.resume = true;
            if (g_sheet_compose.cpu_pending)
                ++frame.diagnostics.compose_cpu_yields;
            else
                ++frame.diagnostics.non_cpu_yields;
            return;
        }
        const bool direct_ready = ready && g_sheet_compose.direct_ready;
        frame.ready[frame.next] = ready;
        if (ready && !frame.grouped_gpu) ++frame.diagnostics.ready_rects;
        if (!ready)
        {
            ++frame.diagnostics.compose_failures;
            frame.diagnostics.compose_last_status = int32_t(g_sheet_compose.outcome);
        }
        if (frame.grouped_gpu && !direct_ready) break;
        if (!frame.grouped_gpu && direct_ready)
        {
            ++frame.diagnostics.direct_api_ok_rects;
            ++frame.diagnostics.direct_presents;
        }
        if (ready) frame.published[frame.next] = g_sheet_compose.composed_rect;
        frame.direct[frame.next] = direct_ready;
        ++frame.next;
        frame.resume              = false;
        if (frame.next < frame.count && nanoTime() - started >= 2000000ULL)
        {
            // Recording several regions may use a full CPU slice even with
            // no pending fence. Preserve the canvas and commands across each
            // yield, and publish only when the complete frame is ready.
            g_sheet_frame_cpu_pending = true;
            ++frame.diagnostics.frame_cpu_yields;
            return;
        }
    }
    // Keep old/new cursor damage and distant rectangles in one publication.
    // Native display service runs only after all ready regions have been copied.
    bool all_output_steps_ok = true;
    if (frame.grouped_gpu)
    {
        const G2DStatus status = sheet_finish_gpu_frame(frame);
        if (status == G2D_PENDING)
        {
            ++frame.diagnostics.non_cpu_yields;
            return;
        }
        all_output_steps_ok = status == G2D_OK;
    }
    for (int i = 0; !frame.grouped_gpu && i < frame.count; ++i)
        if (frame.direct[i])
            continue;
        else if (frame.ready[i])
        {
            const auto &rect = frame.published[i];
            G2DStatus publish_status = G2D_OK;
            const uint64_t publish_started = nanoTime();
            const bool published = sheet_publish_composed_rect(frame.sht, rect, &publish_status);
            frame.diagnostics.publish_ns += sheet_elapsed_ns(publish_started, nanoTime());
            if (published)
            {
                ++frame.diagnostics.published_rects;
                if (rect.x1 == 0 && rect.y1 == 0 && rect.x2 == int(frame.sht->scrx) &&
                    rect.y2 == int(frame.sht->scry))
                {
                    g_sheet_cpu_resync_needed = false;
                    if (g_sheet_presented_gpu) sheet_set_presented_gpu(nullptr);
                }
                const uint64_t present_started = nanoTime();
                sheet_present_frame(frame.sht, &rect);
                frame.diagnostics.present_ns += sheet_elapsed_ns(present_started, nanoTime());
                ++frame.diagnostics.present_calls;
            }
            else
            {
                all_output_steps_ok = false;
                ++frame.diagnostics.publish_failures;
                frame.diagnostics.publish_last_status = int32_t(publish_status);
                refresh_part_sheet(frame.sht, rect.x1, rect.y1, rect.x2, rect.y2);
            }
        }
        else
            all_output_steps_ok = false;
    const uint64_t completed_ns = nanoTime();
    const uint64_t wall_ns = sheet_elapsed_ns(frame.diagnostics.started_ns, completed_ns);
    const auto compose_stats = g_managed_compositor.stats();
    frame.diagnostics.compose_batches = compose_stats.batches - frame.compose_batches_at_start;
    frame.diagnostics.all_output_steps_ok = all_output_steps_ok;
    if (frame.timing.request.requests)
    {
        frame.timing.ready_ns = completed_ns;
        frame.timing.failed = !all_output_steps_ok;
        graphics_gpu_frame_ready(frame.timing);
    }
    const SheetFrameDiagnostics sample = frame.diagnostics;
    const SheetPaintTrace paint = frame.paint;
    const uint64_t compose_gpu = compose_stats.gpu_commands - frame.compose_gpu_at_start;
    const uint64_t compose_cpu = compose_stats.cpu_commands - frame.compose_cpu_at_start;
    frame.active = false;
    frame.sht    = NULL;
    sheet_flush_end();
    if (paint.session)
        graphics_diagnostics_printf(
            "GFXPERF PAINT_OUTPUT session=%llu token=%llu requests=%u rects=%u pixels=%llu "
            "ready=%u direct=%u batches=%llu gpu=%llu cpu=%llu presents=%u fallback=%u ok=%u\n",
            (unsigned long long)paint.session, (unsigned long long)paint.token, sample.requests, sample.damage_rects,
            (unsigned long long)sample.damage_pixels_sum, sample.ready_rects, sample.direct_api_ok_rects,
            (unsigned long long)sample.compose_batches, (unsigned long long)compose_gpu,
            (unsigned long long)compose_cpu, sample.direct_presents, sample.fallbacks,
            unsigned(sample.all_output_steps_ok));
    static uint64_t sequence;
    sheet_frame_emit_diagnostics(sample, ++sequence, wall_ns, completed_ns);
}

static void flush_sheet_damage_queue_frame(SHEET_INFO *sht, bool force)
{
    if (!allow_to_flush || sht == NULL) return;
    const bool worker = graphics_gpu_is_worker();
    if (worker && g_sheet_frame.active)
    {
        if (g_sheet_frame.sht == sht) sheet_continue_frame();
        return;
    }
    if (!sheet_flush_try_begin()) return;

    const uint64_t now = nanoTime();
    // Idle animation checks must not advance the deadline for real damage.
    if (force || !g_sheet_last_animation_ns || now - g_sheet_last_animation_ns >= SHEET_FRAME_INTERVAL_NS)
    {
        g_sheet_last_animation_ns = now;
        graphics_animation_tick(now);
        graphics_highlight_tick(now);
    }

    const uint64_t interval = worker && graphics_gpu_can_present_composed() ? SHEET_GPU_FRAME_INTERVAL_NS
                                                                           : SHEET_FRAME_INTERVAL_NS;
    const uint64_t elapsed = now - g_sheet_frame_slot_ns;
    if (!force && g_sheet_frame_slot_ns && elapsed < interval)
    {
        sheet_flush_end();
        return;
    }

    SheetDamageRect frame_rects[SHEET_DAMAGE_QUEUE_CAPACITY];
    gpu::FrameRequestTime frame_timing{};
    SheetPaintTrace paint{};
    spin_lock(&g_sheet_damage_lock);
    int frame_rect_count =
        sheet_damage_queue_take_frame_locked(sht, frame_rects, SHEET_DAMAGE_QUEUE_CAPACITY, &frame_timing, &paint);
    spin_unlock(&g_sheet_damage_lock);

    if (!frame_rect_count)
    {
        sheet_flush_end();
        return;
    }

    // Absorb up to one late poll without drifting at the scheduler tick rate.
    // Reset after idle time, a forced update, or a clock discontinuity.
    if (force || !g_sheet_frame_slot_ns || elapsed >= 2 * interval)
        g_sheet_frame_slot_ns = now;
    else
        g_sheet_frame_slot_ns += interval;

    // Preserve the area-bounded damage list. There is one active composition,
    // never an unbounded queue of obsolete frames or a fullscreen union.
    if (worker)
    {
        g_sheet_frame       = {};
        g_sheet_frame.sht   = sht;
        g_sheet_frame.count = frame_rect_count;
        g_sheet_frame.paint = paint;
        const auto compose_stats = g_managed_compositor.stats();
        g_sheet_frame.compose_batches_at_start = compose_stats.batches;
        g_sheet_frame.compose_gpu_at_start = compose_stats.gpu_commands;
        g_sheet_frame.compose_cpu_at_start = compose_stats.cpu_commands;
        const uint64_t frame_started_ns = nanoTime();
        uint64_t frame_pixels = 0;
        for (int i = 0; i < frame_rect_count; ++i) frame_pixels += sheet_damage_rect_area(&frame_rects[i]);
        g_sheet_frame.diagnostics.requests = uint32_t(frame_timing.requests);
        g_sheet_frame.diagnostics.first_request_ns = frame_timing.first_ns;
        g_sheet_frame.diagnostics.last_request_ns = frame_timing.last_ns;
        g_sheet_frame.diagnostics.started_ns = frame_started_ns;
        if (frame_timing.requests && frame_pixels * 4 >= uint64_t(sht->scrx) * sht->scry)
        {
            g_sheet_frame.timing.request = frame_timing;
            g_sheet_frame.timing.started_ns = frame_started_ns;
            g_sheet_frame.timing.width = sht->scrx;
            g_sheet_frame.timing.height = sht->scry;
            g_sheet_frame.timing.full = frame_timing.full_requests != 0;
            for (int i = 0; i < frame_rect_count; ++i)
                if (frame_rects[i].x1 == 0 && frame_rects[i].y1 == 0 && frame_rects[i].x2 == int(sht->scrx) &&
                    frame_rects[i].y2 == int(sht->scry))
                    g_sheet_frame.timing.full = true;
            graphics_gpu_frame_started(g_sheet_frame.timing.started_ns);
        }
        for (int i = 0; i < frame_rect_count; ++i)
            g_sheet_frame.rects[i] = frame_rects[i];
        g_sheet_frame.diagnostics.damage_rects = uint32_t(frame_rect_count);
        g_sheet_frame.diagnostics.damage_pixels_sum = frame_pixels;
        g_sheet_frame.active = true;
        sheet_continue_frame();
        return;
    }
    // Application-triggered CPU refreshes retain their synchronous contract.
    for (int i = 0; i < frame_rect_count; ++i)
    {
        const SheetDamageRect &frame = frame_rects[i];
        if (refresh_part_sheet_compose(sht, frame.x1, frame.y1, frame.x2, frame.y2))
        {
            const SheetDamageRect published = g_sheet_compose.composed_rect;
            sheet_present_frame(sht, &published);
        }
    }
    sheet_flush_end();
}

void flush_sheet_damage_queue(SHEET_INFO *sht)
{
    flush_sheet_damage_queue_frame(sht, false);
}

void flush_sheet_damage_queue_now(SHEET_INFO *sht)
{
    flush_sheet_damage_queue_frame(sht, true);
}

// Enter with the flush gate held; return with it released.
static bool copy_presented_gpu_snapshot(SHEET_INFO *sht, SHEET_BUFFER *buffer)
{
    G2DSurface *scene = g_sheet_presented_gpu;
    const uint64_t epoch = g_sheet_presented_gpu_epoch;
    if (scene) g2d_surface_retain(scene);
    sheet_flush_end();
    if (!scene) return false;

    // Wait for the queue with the compositor gate released. If a subsequent
    // presentation reused the same surface during the wait, reject this read
    // rather than copying pixels from a frame that is still being published.
    bool captured = false;
    if (g2d_readback_image(scene) == G2D_OK && sheet_flush_try_begin())
    {
        G2DSurfaceMap map{};
        if (g_sheet_presented_gpu_epoch == epoch && g2d_cpu_begin(scene, G2D_ACCESS_READ, &map) == G2D_OK)
        {
            G2DSurfaceView output{};
            const G2DRect full{0, 0, sht->scrx, sht->scry};
            const G2DSurfaceDesc &desc = map.view.desc;
            captured = desc.width == full.width && desc.height == full.height &&
                       g2d_view_init_packed(&output, buffer, full.width, full.height, G2D_RGBA8888,
                                            G2D_ACCESS_WRITE) == G2D_OK &&
                       g2d_blit(&output, 0, 0, &map.view, &full, G2D_COPY_RGBA, 0) == G2D_OK;
            g2d_cpu_end(&map, nullptr);
        }
        sheet_flush_end();
    }
    g2d_surface_release(scene);
    return captured;
}

bool copy_screen_snapshot(SHEET_INFO *sht, SHEET_BUFFER *buffer, size_t pixel_capacity)
{
    if (sht == NULL || sht->temp_buffer == NULL || buffer == NULL) return false;

    size_t pixel_count;
    size_t byte_count;
    if (!checked_size_mul((size_t)sht->scrx, (size_t)sht->scry, &pixel_count) || pixel_count == 0 ||
        pixel_capacity < pixel_count || !checked_size_mul(pixel_count, sizeof(SHEET_BUFFER), &byte_count))
        return false;

    // The sheet metadata lock does not protect writes to the composed frame.
    if (!sheet_flush_try_begin()) return false;
    if (g_sheet_cpu_resync_needed) return copy_presented_gpu_snapshot(sht, buffer);
    memcpy(buffer, sht->temp_buffer, byte_count);
    sheet_flush_end();
    return true;
}

uint32_t get_hor()
{
    return fbc_addr->horizontal_resolution;
}

uint32_t get_ver()
{
    return fbc_addr->vertical_resolution;
}

static void sheet_copy_2d(SHEET *dst_sheet, SHEET_BUFFER *src, uint32_t dst_x, uint32_t dst_y, uint32_t width,
                          uint32_t height, bool blend, uint32_t mode)
{
    if (!dst_sheet || !src) return;
    int dx = (int)dst_x, dy = (int)dst_y, sx = 0, sy = 0, w = (int)width, h = (int)height;
    if (!clip_sheet_copy_region(dst_sheet, &dx, &dy, &sx, &sy, &w, &h)) return;
    G2DSurfaceView target = {}, source = {};
    if (g2d_view_init_packed(&target, dst_sheet->buffer, dst_sheet->width, dst_sheet->height, G2D_RGBA8888,
                             G2D_ACCESS_READ_WRITE) != G2D_OK ||
        g2d_view_init_packed(&source, src, width, height, G2D_RGBA8888, G2D_ACCESS_READ) != G2D_OK)
        return;
    G2DRect area = {sx, sy, (uint32_t)w, (uint32_t)h};
    if (blend)
        g2d_composite(&target, dx, dy, &source, &area, mode);
    else
        g2d_blit(&target, dx, dy, &source, &area, mode, 10);
}

void copy_buffer_by_id(SHEET_INFO *sht, SHEET *dst_sheet, SHEET_BUFFER *src, uint32_t dst_x, uint32_t dst_y,
                       uint32_t width, uint32_t height)
{
    sheet_copy_2d(dst_sheet, src, dst_x, dst_y, width, height, false, G2D_COPY_RGBA);
}

void copy_buffer_by_id_without_alpha(SHEET_INFO *sht, SHEET *dst_sheet, SHEET_BUFFER *src, uint32_t dst_x,
                                     uint32_t dst_y, uint32_t width, uint32_t height)
{
    sheet_copy_2d(dst_sheet, src, dst_x, dst_y, width, height, false, G2D_COPY_ALPHA_TEST);
}

void copy_buffer_blend_by_id(SHEET_INFO *sht, SHEET *dst_sheet, SHEET_BUFFER *src, uint32_t dst_x, uint32_t dst_y,
                             uint32_t width, uint32_t height)
{
    sheet_copy_2d(dst_sheet, src, dst_x, dst_y, width, height, true, G2D_BLEND_LEGACY_COVERAGE);
}

void *get_sheet_buffer(SHEET_INFO *sht, SHEET *csheet)
{
    if (!csheet) return NULL;
    return csheet->buffer;
}

SHEET *found_sheet_byid(SHEET_INFO *sht, SHEET *csheet)
{
    return sheet_contains(sht, csheet) ? csheet : NULL;
}
