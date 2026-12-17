#include <x3api.h>
#include <libsys.h>
#include <krlibc.h>
#include <user/settings.h>
#include "fm_proto.h"

#define FM_CLOCK_MONOTONIC 1

typedef struct {
    UINT64 tv_sec;
    UINT64 tv_nsec;
} fm_timespec;

UINT64 fm_clock_ns()
{
    fm_timespec ts;
    memset(&ts, 0, sizeof(ts));
    enter_syscall(SYS_CLOCK_GETTIME, FM_CLOCK_MONOTONIC, (UINT64)&ts, 0, 0, 0, 0);
    return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

bool first_click = false;
bool double_click = false;
int double_click_file_index = -1;
UINT64 clicktime_recorder = 0;
int last_click_file_index = -1;

void fm_reset_click()
{
    first_click = false;
    double_click = false;
    double_click_file_index = -1;
    last_click_file_index = -1;
}

int click_x = 0;
int click_y = 0;

int choosing_index = -1;
int choosing_history = -1;

bool yicixing_lock = false;

bool need_paint = false;

static const char *fm_sidebar_paths[] = {"/", "/users", "/apps", "/system", "/mnt"};
static const int fm_sidebar_path_count = sizeof(fm_sidebar_paths) / sizeof(fm_sidebar_paths[0]);

static void set_scroll_base(int base)
{
    int old_base = file_count_base;
    file_count_base = base;
    fm_clamp_scroll_base();
    if (file_count_base != old_base)
    {
        choosing_index = -1;
        first_click = false;
        fm_invalidate(FM_LIST);
    }
}

static bool get_clicked_file_index(int x, int y, int *file_index, int *visible_index)
{
    if (fm_is_mount_view())
    {
        int index = fm_mount_item_at(x, y);
        if (index < 0) return false;
        *visible_index = index;
        *file_index = file_count_base + index;
        return true;
    }
    int left = fm_sidebar_width() + 4;
    int right = need_duopage ? fmr_width - 22 : fmr_width - 1;
    if (x < left || x > right || y < fm_list_top())
    {
        return false;
    }

    int current_visible_index = (y - fm_list_top()) / fm_row_height();
    int visible_count = file_count - file_count_base;
    int visible_rows = fm_visible_rows();
    if (visible_count > visible_rows)
    {
        visible_count = visible_rows;
    }

    if (visible_count <= 0 || current_visible_index < 0 || current_visible_index >= visible_count)
    {
        return false;
    }

    *visible_index = current_visible_index;
    *file_index = file_count_base + current_visible_index;
    return true;
}

bool fm_handle_sidebar_click(int x, int y)
{
    int index = -1;
    for (int item = 0; item < fm_sidebar_path_count; ++item)
    {
        XTextRect rectangle;
        if (fm_sidebar_item_rect(item, &rectangle) && x >= rectangle.x && x < rectangle.x + rectangle.width &&
            y >= rectangle.y && y < rectangle.y + rectangle.height)
        {
            index = item;
            break;
        }
    }
    if (index < 0) return false;

    record_current_path();
    strcpy(current_path, fm_sidebar_paths[index]);
    file_count_base = 0;
    choosing_index = -1;
    first_click = false;
    double_click = false;
    fm_invalidate(FM_LAYOUT);
    return true;
}

static bool point_in_rect(int x, int y, int x1, int y1, int x2, int y2)
{
    return x >= x1 && x <= x2 && y >= y1 && y <= y2;
}

static bool scrollbar_dragging;
static bool scrollbar_click;
static int scrollbar_offset;

void register_scrollbar_position(int position)
{
    int x1, y1, x2, y2, tx1, ty1, tx2, ty2;
    if (!fm_scrollbar_rect(&x1, &y1, &x2, &y2) ||
        !fm_scrollbar_thumb_rect(&tx1, &ty1, &tx2, &ty2)) return;
    int travel = (y2 - y1) - (ty2 - ty1);
    if (travel <= 0) return;
    if (position < 0) position = 0;
    if (position > travel) position = travel;
    set_scroll_base((position * fm_max_scroll_base() + travel / 2) / travel);
}

void fm_scrollbar_press(int x, int y)
{
    scrollbar_dragging = false;
    scrollbar_click = false;
    int x1, y1, x2, y2, tx1, ty1, tx2, ty2;
    if (!fm_scrollbar_rect(&x1, &y1, &x2, &y2) || !point_in_rect(x, y, x1, y1, x2, y2) ||
        !fm_scrollbar_thumb_rect(&tx1, &ty1, &tx2, &ty2)) return;
    scrollbar_dragging = true;
    scrollbar_click = true;
    first_click = false;
    scrollbar_offset = point_in_rect(x, y, tx1, ty1, tx2, ty2) ? y - ty1 : (ty2 - ty1) / 2;
    register_scrollbar_position(y - y1 - scrollbar_offset);
}

void fm_scrollbar_move(int x, int y)
{
    (void)x;
    if (!scrollbar_dragging) return;
    int x1, y1, x2, y2;
    if (fm_scrollbar_rect(&x1, &y1, &x2, &y2)) register_scrollbar_position(y - y1 - scrollbar_offset);
}

void fm_scrollbar_release() { scrollbar_dragging = false; }
bool fm_scrollbar_consumed_click()
{
    bool consumed = scrollbar_click;
    scrollbar_click = false;
    return consumed;
}

void register_scrollbar_click(int x, int y)
{
    // Compatibility for callers that supply a complete click without a press.
    fm_scrollbar_press(x, y);
    fm_scrollbar_release();
    fm_scrollbar_consumed_click();
}

void register_scroll_wheel(int delta)
{
    if (!need_duopage || delta == 0) return;
    // Coalesced wheel input may span many events; avoid signed overflow.
    if (delta > 1024) delta = 1024;
    if (delta < -1024) delta = -1024;
    int step = fm_is_mount_view() ? fm_tile_columns() : 3;
    set_scroll_base(file_count_base - delta * step);
}

void fm_select_item_at(int x, int y)
{
    int current_file_index = -1;
    int current_visible_index = -1;
    if (!get_clicked_file_index(x, y, &current_file_index, &current_visible_index))
    {
        return;
    }

    choosing_history = choosing_index;
    choosing_index = current_visible_index;
    first_click = false;
    double_click = false;
    double_click_file_index = -1;
    last_click_file_index = current_file_index;
    if (choosing_history != choosing_index)
    {
        refresh_choose_change(choosing_history, choosing_index);
    }
}

void register_click(int x, int y, UINT64 timestamp)
{

    if (fm_scrollbar_consumed_click()) return;
    if (yicixing_lock)
    {
        yicixing_lock = false;
        return;
    }
    
    click_x = x;
    click_y = y;

    if (fm_handle_sidebar_click(x, y))
    {
        return;
    }

    int  current_file_index = -1;
    int  current_visible_index = -1;
    bool click_on_file = get_clicked_file_index(x, y, &current_file_index, &current_visible_index);
    UINT64 current_time = timestamp;

    if (click_on_file && first_click && current_time >= clicktime_recorder &&
        current_time - clicktime_recorder < fm_double_click_timeout_ns() &&
        current_file_index == last_click_file_index)
    {
        double_click = true;
        double_click_file_index = current_file_index;
        first_click = false;
    }
    else
    {
        double_click = false;
        double_click_file_index = -1;
        first_click = click_on_file;
        clicktime_recorder = click_on_file ? current_time : 0;
    }

    last_click_file_index = click_on_file ? current_file_index : -1;

    if (x >= 5 && x <= 23 && y >= 4 && y <= 22)
    {
        revert_path(current_path);
        fm_invalidate(FM_LAYOUT);
    }
    else if (x >= 29 && x <= 47 && y >= 4 && y <= 22)
    {
        if (path_p != path_r)
        {
            if (path_p == 0) { path_p = 19; }
            else { path_p--; }
            strcpy(current_path, path_his[path_p]);

            fm_invalidate(FM_LAYOUT);
        }
    }
    
    register_scrollbar_click(x, y);

    if (click_on_file)
    {
        if (double_click)
        {
            choosing_history = choosing_index;
            choosing_index = current_visible_index;
            return;
        }

        choosing_history = choosing_index;
        choosing_index = current_visible_index;
        if (choosing_history != choosing_index)
        {
            refresh_choose_change(choosing_history, choosing_index);
        }
    }
}
