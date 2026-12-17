#include <xtext_layout.h>
#include <x3api.h>
#include <ime_utf8.h>
#include <krlibc.h>
#include <stdio.h>
#include <xj380_i18n.h>

#define TASKMGR_WIDTH  860
#define TASKMGR_HEIGHT 540
#define TASKMGR_MAX_TASKS 192
#define TASKMGR_ROW_H 22
#define TASKMGR_TABLE_Y 128
#define TASKMGR_TAB_Y 64
#define TASKMGR_TAB_H 28
#define TASKMGR_HISTORY 60

#define COLOR_BG          0xf4f6f8ff
#define COLOR_HEADER      0x203040ff
#define COLOR_PANEL       0xffffffff
#define COLOR_LINE        0xd7dde4ff
#define COLOR_TEXT        0x14202bff
#define COLOR_MUTED       0x667381ff
#define COLOR_SELECTED    0xdbeafeff
#define COLOR_DANGER      0xb42318ff
#define COLOR_PRIMARY     0x1f6febff
#define COLOR_DISABLED    0xa9b2bdff
#define COLOR_CPU         0x1f6febff
#define COLOR_MEMORY      0x1f9d55ff
#define COLOR_CPU_FILL    0xe8f1ffff
#define COLOR_MEMORY_FILL 0xe5f7ecff
#define COLOR_GRID        0xe7ebf0ff
#define COLOR_USAGE_TRACK 0xedf1f4ff
#define COLOR_CPU_BAR     0xcfe2ffff
#define COLOR_MEMORY_BAR  0xd5f0e0ff
#define COLOR_USAGE_HIGH  0xfbd5d2ff

enum TaskMgrTab
{
    TASKS_TAB = 0,
    PERFORMANCE_TAB = 1
};

enum TaskSortMode
{
    TASK_SORT_NONE = 0,
    TASK_SORT_CPU_DESC,
    TASK_SORT_CPU_ASC,
    TASK_SORT_MEMORY_DESC,
    TASK_SORT_MEMORY_ASC
};

static HDLE          g_window;
static XapiTaskInfo  g_tasks[TASKMGR_MAX_TASKS];
static XapiTaskInfo  g_previous_tasks[TASKMGR_MAX_TASKS];
static UINT64        g_task_count = 0;
static UINT64        g_previous_task_count = 0;
static UINT64        g_previous_total_ticks = 0;
static UINT64        g_task_cpu_percent[TASKMGR_MAX_TASKS];
static bool          g_have_task_cpu_baseline = false;
static TaskSortMode  g_sort_mode = TASK_SORT_NONE;
static int           g_scroll_top = 0;
static int           g_selected_index = -1;
static UINT64        g_selected_pid = 0;
static UINT64        g_selected_tid = 0;
static UINT64        g_width = TASKMGR_WIDTH;
static UINT64        g_height = TASKMGR_HEIGHT;
static char          g_status[128] = "就绪。";
static bool          g_need_redraw = true;
static int           g_language = XJ380_LANGUAGE_ZH_CN;
static TaskMgrTab    g_tab = TASKS_TAB;
static XapiSystemStats g_stats;
static XapiSystemStats g_previous_stats;
static bool           g_have_previous_stats = false;
static bool           g_stats_valid = false;
static UINT64         g_cpu_history[TASKMGR_HISTORY];
static UINT64         g_memory_history[TASKMGR_HISTORY];
static int             g_history_count = 0;
static UINT64         g_last_cpu_percent = 0;
static UINT64         g_last_memory_percent = 0;

static UINT64 clamp_percent(UINT64 value);
static void update_task_cpu_usage(UINT64 total_ticks);

static char *taskmgr_tr(const char *key)
{
    return (char *)xapi_Translate(g_language, key, NULL);
}

static void set_status_text(const char *key)
{
    memset(g_status, 0, sizeof(g_status));
    strncpy(g_status, taskmgr_tr(key), sizeof(g_status) - 1);
}

static const char *status_name(UINT32 status)
{
    switch (status)
    {
    case 0: return taskmgr_tr("taskmgr.created");
    case 1: return taskmgr_tr("taskmgr.running");
    case 2: return taskmgr_tr("taskmgr.waiting");
    case 3: return taskmgr_tr("taskmgr.ended");
    case 4: return taskmgr_tr("taskmgr.starting");
    case 5: return taskmgr_tr("taskmgr.mutex");
    case 6: return taskmgr_tr("taskmgr.exited");
    case 7: return taskmgr_tr("taskmgr.zombie");
    default: return "?";
    }
}

static const char *level_name(UINT64 level)
{
    switch (level)
    {
    case 0: return taskmgr_tr("taskmgr.kernel");
    case 1: return taskmgr_tr("taskmgr.idle");
    case 2: return taskmgr_tr("taskmgr.app");
    default: return "?";
    }
}

static void clamp_scroll()
{
    int visible_rows = ((int)g_height - TASKMGR_TABLE_Y - 56) / TASKMGR_ROW_H;
    if (visible_rows < 1) visible_rows = 1;
    int max_top = (int)g_task_count - visible_rows;
    if (max_top < 0) max_top = 0;
    if (g_scroll_top < 0) g_scroll_top = 0;
    if (g_scroll_top > max_top) g_scroll_top = max_top;
}

static void remember_selection()
{
    if (g_selected_index >= 0 && g_selected_index < (int)g_task_count)
    {
        g_selected_pid = g_tasks[g_selected_index].pid;
        g_selected_tid = g_tasks[g_selected_index].tid;
    }
}

static void restore_selection()
{
    g_selected_index = -1;
    for (int i = 0; i < (int)g_task_count; ++i)
    {
        if (g_tasks[i].pid == g_selected_pid && g_tasks[i].tid == g_selected_tid)
        {
            g_selected_index = i;
            break;
        }
    }
}

static int find_previous_task(const XapiTaskInfo *task)
{
    for (int i = 0; i < (int)g_previous_task_count; ++i)
    {
        if (g_previous_tasks[i].pid == task->pid) return i;
    }
    return -1;
}

static bool task_sort_should_swap(int first, int second)
{
    switch (g_sort_mode)
    {
    case TASK_SORT_CPU_DESC: return g_task_cpu_percent[second] > g_task_cpu_percent[first];
    case TASK_SORT_CPU_ASC: return g_task_cpu_percent[second] < g_task_cpu_percent[first];
    case TASK_SORT_MEMORY_DESC: return g_tasks[second].memory_bytes > g_tasks[first].memory_bytes;
    case TASK_SORT_MEMORY_ASC: return g_tasks[second].memory_bytes < g_tasks[first].memory_bytes;
    default: return false;
    }
}

static void sort_tasks()
{
    if (g_sort_mode == TASK_SORT_NONE) return;

    for (int i = 0; i < (int)g_task_count; ++i)
    {
        for (int j = i + 1; j < (int)g_task_count; ++j)
        {
            if (!task_sort_should_swap(i, j)) continue;
            XapiTaskInfo task = g_tasks[i];
            g_tasks[i] = g_tasks[j];
            g_tasks[j] = task;
            UINT64 percent = g_task_cpu_percent[i];
            g_task_cpu_percent[i] = g_task_cpu_percent[j];
            g_task_cpu_percent[j] = percent;
        }
    }
}

static void update_task_cpu_usage(UINT64 total_ticks)
{
    UINT64 total_delta = 0;
    if (g_have_task_cpu_baseline && total_ticks >= g_previous_total_ticks)
        total_delta = total_ticks - g_previous_total_ticks;

    for (int i = 0; i < (int)g_task_count; ++i)
    {
        g_task_cpu_percent[i] = 0;
        int previous = find_previous_task(&g_tasks[i]);
        if (total_delta == 0 || previous < 0 ||
            g_tasks[i].cpu_runtime_ticks < g_previous_tasks[previous].cpu_runtime_ticks)
            continue;

        UINT64 runtime_delta = g_tasks[i].cpu_runtime_ticks - g_previous_tasks[previous].cpu_runtime_ticks;
        g_task_cpu_percent[i] = clamp_percent((runtime_delta * 100 + total_delta / 2) / total_delta);
    }

    memcpy(g_previous_tasks, g_tasks, sizeof(XapiTaskInfo) * g_task_count);
    g_previous_task_count = g_task_count;
    g_previous_total_ticks = total_ticks;
    g_have_task_cpu_baseline = true;
    sort_tasks();
}

static void load_tasks()
{
    remember_selection();
    memset(g_tasks, 0, sizeof(g_tasks));
    g_task_count = xapi_GetTaskList(g_tasks, TASKMGR_MAX_TASKS);
    if (g_task_count > TASKMGR_MAX_TASKS) g_task_count = TASKMGR_MAX_TASKS;
    XapiSystemStats stats;
    memset(&stats, 0, sizeof(stats));
    UINT64 total_ticks = xapi_GetSystemStats(&stats) == 0 ? stats.cpu_total_ticks : g_previous_total_ticks;
    update_task_cpu_usage(total_ticks);
    restore_selection();
    clamp_scroll();
}

static bool selected_process_can_end()
{
    if (g_selected_index < 0 || g_selected_index >= (int)g_task_count) return false;
    return g_tasks[g_selected_index].task_level == 2;
}

static void draw_button(int x1, int y1, int x2, int y2, const char *text, UINT32 color)
{
    xapi_DrawRect(g_window, x1, y1, x2, y2, color, true);
    xapi_DrawRect(g_window, x1, y1, x2, y2, 0x00000024, false);
    xtext_draw_ui_rect(g_window, x1 + 4, y1, x2 - x1 - 7, y2 - y1 + 1,
                       text, 10, 0xffffffff, XTEXT_ALIGN_CENTER, 8);
}

static UINT64 clamp_percent(UINT64 value)
{
    return value > 100 ? 100 : value;
}

static UINT64 task_memory_percent(const XapiTaskInfo *task)
{
    if (!g_stats_valid || g_stats.memory_total_bytes == 0) return 0;
    return clamp_percent((task->memory_bytes * 100 + g_stats.memory_total_bytes / 2) /
                         g_stats.memory_total_bytes);
}

static void draw_usage_bar(int left, int right, int y, UINT64 percent, UINT32 color)
{
    if (right <= left) return;
    percent = clamp_percent(percent);
    int top = y + 3;
    int bottom = y + TASKMGR_ROW_H - 4;
    xapi_DrawRect(g_window, left, top, right, bottom, COLOR_USAGE_TRACK, true);
    if (percent == 0) return;

    int fill_right = left + (right - left) * (int)percent / 100;
    if (fill_right == left) ++fill_right;
    xapi_DrawRect(g_window, left, top, fill_right, bottom,
                  percent >= 80 ? COLOR_USAGE_HIGH : color, true);
}

static void append_history(UINT64 *history, UINT64 value)
{
    if (g_history_count < TASKMGR_HISTORY)
    {
        history[g_history_count] = value;
        return;
    }
    for (int i = 1; i < TASKMGR_HISTORY; ++i) history[i - 1] = history[i];
    history[TASKMGR_HISTORY - 1] = value;
}

static void sample_system_stats()
{
    XapiSystemStats stats;
    memset(&stats, 0, sizeof(stats));
    if (xapi_GetSystemStats(&stats) != 0 || stats.memory_total_bytes == 0)
    {
        g_stats_valid = false;
        return;
    }

    bool cpu_sample_valid = false;
    UINT64 cpu_percent = 0;
    if (g_have_previous_stats && stats.cpu_total_ticks >= g_previous_stats.cpu_total_ticks &&
        stats.cpu_busy_ticks >= g_previous_stats.cpu_busy_ticks)
    {
        UINT64 total_delta = stats.cpu_total_ticks - g_previous_stats.cpu_total_ticks;
        UINT64 busy_delta = stats.cpu_busy_ticks - g_previous_stats.cpu_busy_ticks;
        if (total_delta != 0)
        {
            cpu_percent = (busy_delta * 100 + total_delta / 2) / total_delta;
            cpu_sample_valid = true;
        }
    }
    UINT64 used_bytes = stats.memory_total_bytes > stats.memory_free_bytes
                            ? stats.memory_total_bytes - stats.memory_free_bytes : 0;
    UINT64 memory_percent = (used_bytes * 100 + stats.memory_total_bytes / 2) / stats.memory_total_bytes;
    g_stats = stats;
    g_previous_stats = stats;
    g_have_previous_stats = true;
    g_stats_valid = true;
    g_last_cpu_percent = clamp_percent(cpu_percent);
    g_last_memory_percent = clamp_percent(memory_percent);
    if (cpu_sample_valid)
    {
        append_history(g_cpu_history, g_last_cpu_percent);
        append_history(g_memory_history, g_last_memory_percent);
        if (g_history_count < TASKMGR_HISTORY) ++g_history_count;
    }
}

static void draw_metric_chart(int x, int y, int width, int height, const char *title, const char *unit,
                              const UINT64 *history, UINT32 color, UINT32 fill_color)
{
    const int line_height = xtext_mono_cell().height;
    XTextMetrics ticks = xtext_metrics(XTEXT_FONT_MONO, 10, "100");
    XTextMetrics unit_metrics = xtext_metrics(XTEXT_FONT_MONO, 10, unit);
    const int reference_height = ticks.reference_bottom - ticks.reference_top;
    const int left = x + 8 + ticks.ink_right - ticks.ink_left + 4;
    const int right = x + width - 10;
    // Leave a complete title row and half a tick label above the first grid
    // line. The old 24px plot offset made the title overlap its 100% label.
    const int top = y + line_height + (reference_height + 1) / 2 + 4;
    const int bottom = y + height - line_height;
    xtext_draw_mono_row(g_window, x + 10, y, line_height, (char *)title, COLOR_TEXT);
    xtext_draw_mono_row(g_window, right - unit_metrics.ink_right + unit_metrics.ink_left,
                        y, line_height, (char *)unit, COLOR_MUTED);
    xapi_DrawRect(g_window, left, top, right, bottom, COLOR_PANEL, true);
    if (g_stats_valid && g_history_count > 0)
    {
        for (int i = 0; i < g_history_count; ++i)
        {
            int bar_left = left + (right - left) * i / (TASKMGR_HISTORY - 1);
            int bar_right = i + 1 < TASKMGR_HISTORY
                                ? left + (right - left) * (i + 1) / (TASKMGR_HISTORY - 1) - 1
                                : right - 1;
            int bar_top = bottom - (bottom - top) * (int)clamp_percent(history[i]) / 100;
            if (bar_right < bar_left) bar_right = bar_left;
            xapi_DrawRect(g_window, bar_left, bar_top, bar_right, bottom - 1, fill_color, true);
        }
    }
    xapi_DrawRect(g_window, left, top, right, bottom, COLOR_LINE, false);
    for (int level = 0; level <= 2; ++level)
    {
        int gy = top + (bottom - top) * level / 2;
        xapi_DrawLine(g_window, left + 1, gy, right - 1, gy, COLOR_GRID);
    }
    for (int tick = 0; tick < 3; ++tick)
    {
        const char *label = tick == 0 ? "100" : tick == 1 ? "50" : "0";
        XTextMetrics tick_metrics = xtext_metrics(XTEXT_FONT_MONO, 10, label);
        int center_y = top + (bottom - top) * tick / 2;
        xtext_draw_mono_row(g_window, left - 4 - tick_metrics.ink_right + tick_metrics.ink_left,
                            center_y - line_height / 2, line_height, (char *)label, COLOR_MUTED);
    }
    if (!g_stats_valid || g_history_count == 0) return;

    if (g_history_count >= 2)
    {
        for (int i = 1; i < g_history_count; ++i)
        {
            int x1 = left + (right - left) * (i - 1) / (TASKMGR_HISTORY - 1);
            int x2 = left + (right - left) * i / (TASKMGR_HISTORY - 1);
            int y1 = bottom - (bottom - top) * (int)clamp_percent(history[i - 1]) / 100;
            int y2 = bottom - (bottom - top) * (int)clamp_percent(history[i]) / 100;
            xapi_DrawLine(g_window, x1, y1, x2, y2, color);
        }
    }

    int latest = g_history_count - 1;
    int latest_x = left + (right - left) * latest / (TASKMGR_HISTORY - 1);
    int latest_y = bottom - (bottom - top) * (int)clamp_percent(history[latest]) / 100;
    int marker_x = latest_x;
    int marker_y = latest_y;
    if (marker_x < left + 3) marker_x = left + 3;
    if (marker_x > right - 3) marker_x = right - 3;
    if (marker_y < top + 3) marker_y = top + 3;
    if (marker_y > bottom - 3) marker_y = bottom - 3;
    xapi_DrawRect(g_window, marker_x - 3, marker_y - 3, marker_x + 3, marker_y + 3, COLOR_PANEL, true);
    xapi_DrawRect(g_window, marker_x - 2, marker_y - 2, marker_x + 2, marker_y + 2, color, true);

    if (right - left >= 160)
    {
        if (g_history_count == TASKMGR_HISTORY)
            xtext_draw_mono_row(g_window, left, bottom, line_height, taskmgr_tr("taskmgr.60s_ago"), COLOR_MUTED);
        char *now_label = taskmgr_tr("taskmgr.now");
        XTextMetrics now_metrics = xtext_metrics(XTEXT_FONT_MONO, 10, now_label);
        int now_width = now_metrics.ink_right - now_metrics.ink_left;
        int now_x = latest_x - now_width / 2;
        if (now_x < left) now_x = left;
        if (now_x > right - now_width) now_x = right - now_width;
        xtext_draw_mono_row(g_window, now_x, bottom, line_height, now_label, COLOR_MUTED);
    }
}

static int taskmgr_tab_width(int tab)
{
    const char *label = tab == TASKS_TAB ? taskmgr_tr("taskmgr.tasks") : taskmgr_tr("taskmgr.performance");
    int width = xtext_metrics(XTEXT_FONT_MONO, 10, label).advance_x + 28;
    return width < 80 ? 80 : width;
}

static void draw_tabs()
{
    int first_right = 18 + taskmgr_tab_width(TASKS_TAB);
    int right = first_right + taskmgr_tab_width(PERFORMANCE_TAB);
    xapi_DrawRect(g_window, 18, TASKMGR_TAB_Y, right, TASKMGR_TAB_Y + TASKMGR_TAB_H, COLOR_PANEL, true);
    xapi_DrawRect(g_window, 18, TASKMGR_TAB_Y, right, TASKMGR_TAB_Y + TASKMGR_TAB_H, COLOR_LINE, false);
    xapi_DrawRect(g_window, g_tab == TASKS_TAB ? 19 : first_right + 1, TASKMGR_TAB_Y + 1,
                  g_tab == TASKS_TAB ? first_right - 1 : right - 1, TASKMGR_TAB_Y + TASKMGR_TAB_H - 1,
                  COLOR_PRIMARY, true);
    xapi_DrawLine(g_window, first_right, TASKMGR_TAB_Y, first_right, TASKMGR_TAB_Y + TASKMGR_TAB_H, COLOR_LINE);
    xtext_draw_mono_rect(g_window, 18, TASKMGR_TAB_Y, first_right - 18, TASKMGR_TAB_H,
                          taskmgr_tr("taskmgr.tasks"), g_tab == TASKS_TAB ? 0xffffffff : COLOR_TEXT);
    xtext_draw_mono_rect(g_window, first_right, TASKMGR_TAB_Y, right - first_right, TASKMGR_TAB_H,
                          taskmgr_tr("taskmgr.performance"), g_tab == PERFORMANCE_TAB ? 0xffffffff : COLOR_TEXT);
}

static void render_performance()
{
    xapi_DrawRect(g_window, 18, 102, (UINT32)g_width - 18, (UINT32)g_height - 48, COLOR_PANEL, true);
    xapi_DrawRect(g_window, 18, 102, (UINT32)g_width - 18, (UINT32)g_height - 48, COLOR_LINE, false);
    if (!g_stats_valid)
    {
        xapi_DrawMonoTextTop(g_window, 34, 122, taskmgr_tr("taskmgr.performance_data_unavailable"), COLOR_DANGER);
        return;
    }

    char cpu[32], memory[64], value[24];
    uint64_to_string(g_last_cpu_percent, value, sizeof(value));
    snprintf(cpu, sizeof(cpu), "%s%s%%", taskmgr_tr("taskmgr.cpu_usage"), value);
    UINT64 used_bytes = g_stats.memory_total_bytes > g_stats.memory_free_bytes
                            ? g_stats.memory_total_bytes - g_stats.memory_free_bytes : 0;
    uint64_to_string(used_bytes / (1024 * 1024), value, sizeof(value));
    snprintf(memory, sizeof(memory), "%s%sM / ", taskmgr_tr("taskmgr.memory"), value);
    uint64_to_string(g_stats.memory_total_bytes / (1024 * 1024), value, sizeof(value));
    size_t memory_length = strlen(memory);
    snprintf(memory + memory_length, sizeof(memory) - memory_length, "%sM ( ", value);
    uint64_to_string(g_last_memory_percent, value, sizeof(value));
    memory_length = strlen(memory);
    snprintf(memory + memory_length, sizeof(memory) - memory_length, "%s%%)", value);
    xapi_DrawMonoTextTop(g_window, 34, 114, cpu, COLOR_TEXT);
    xapi_DrawMonoTextTop(g_window, 250, 114, memory, COLOR_TEXT);

    int chart_width = (int)g_width - 56;
    int chart_height = ((int)g_height - 214) / 2;
    if (chart_width < 100 || chart_height < 64)
    {
        xapi_DrawMonoTextTop(g_window, 34, 146, taskmgr_tr("taskmgr.window_is_too_small_for_charts"),
                        COLOR_MUTED);
        return;
    }
    draw_metric_chart(28, 146, chart_width, chart_height, taskmgr_tr("taskmgr.cpu"), "%", g_cpu_history, COLOR_CPU,
                      COLOR_CPU_FILL);
    draw_metric_chart(28, 156 + chart_height, chart_width, chart_height, taskmgr_tr("taskmgr.memory_2"), "%",
                      g_memory_history, COLOR_MEMORY, COLOR_MEMORY_FILL);
}

// Keep one table cell from painting into its neighbor. Elide on scalar
// boundaries using the mono face's advance, rather than byte/character counts.
static void draw_table_text(int x, int y, int width, const char *text, UINT32 color)
{
    char label[128];
    strncpy(label, text, sizeof(label) - 1);
    label[sizeof(label) - 1] = '\0';
    XTextStyle style = xtext_style(XTEXT_FONT_MONO, 10, XTEXT_ANCHOR_REFERENCE);
    XTextMetrics metrics = xtext_metrics(XTEXT_FONT_MONO, 10, label);
    if (metrics.advance_x > width)
    {
        size_t length = strlen(label);
        int dots = xtext_metrics(XTEXT_FONT_MONO, 10, "...").advance_x;
        while (length && metrics.advance_x + dots > width)
        {
            length = ime_utf8_previous(label, length);
            label[length] = '\0';
            metrics = xtext_metrics(XTEXT_FONT_MONO, 10, label);
        }
        if (length + 3 < sizeof(label)) strcpy(label + length, "...");
    }
    XTextRect clip = {x, y, width, TASKMGR_ROW_H};
    xapi_DrawTextEx(g_window, x, xtext_reference_y(y, TASKMGR_ROW_H, XTEXT_FONT_MONO, 10),
                    label, &style, color, &clip);
}

static void draw_task_row(int row, int task_index)
{
    int y = TASKMGR_TABLE_Y + row * TASKMGR_ROW_H;
    bool selected = task_index == g_selected_index;
    XapiTaskInfo *task = &g_tasks[task_index];

    xapi_DrawRect(g_window, 18, y, (UINT32)g_width - 18, y + TASKMGR_ROW_H - 1,
                  selected ? COLOR_SELECTED : COLOR_PANEL, true);

    char pid[16], tid[16], cpu[16], wins[16], mem[24], threads[16];
    uint64_to_string(task->pid, pid, sizeof(pid));
    uint64_to_string(task->tid, tid, sizeof(tid));
    uint64_to_string(g_task_cpu_percent[task_index], cpu, sizeof(cpu));
    strcat(cpu, "%");
    uint64_to_string(task->window_count, wins, sizeof(wins));
    uint64_to_string(task->thread_count, threads, sizeof(threads));

    UINT64 mem_kb = task->memory_bytes / 1024;
    if (mem_kb >= 1024)
    {
        UINT64 mem_mb = mem_kb / 1024;
        uint64_to_string(mem_mb, mem, sizeof(mem));
        strcat(mem, "M");
    }
    else
    {
        uint64_to_string(mem_kb, mem, sizeof(mem));
        strcat(mem, "K");
    }

    UINT64 memory_percent = task_memory_percent(task);
    draw_usage_bar(746, 804, y, memory_percent, COLOR_MEMORY_BAR);
    draw_usage_bar(806, 840, y, g_task_cpu_percent[task_index], COLOR_CPU_BAR);

    draw_table_text(26, y, 40, pid, COLOR_TEXT);
    draw_table_text(72, y, 44, tid, COLOR_TEXT);
    draw_table_text(122, y, 138, task->process_name, COLOR_TEXT);
    draw_table_text(266, y, 138, task->thread_name, COLOR_TEXT);
    draw_table_text(410, y, 78, status_name(task->process_status), COLOR_MUTED);
    draw_table_text(494, y, 78, status_name(task->thread_status), COLOR_MUTED);
    draw_table_text(578, y, 58, level_name(task->task_level), COLOR_MUTED);
    draw_table_text(642, y, 54, threads, COLOR_TEXT);
    draw_table_text(702, y, 46, wins, COLOR_TEXT);
    draw_table_text(754, y, 50, mem, COLOR_TEXT);
    draw_table_text(806, y, 36, cpu, COLOR_TEXT);

    xapi_DrawLine(g_window, 18, y + TASKMGR_ROW_H - 1, (UINT32)g_width - 18, y + TASKMGR_ROW_H - 1, COLOR_LINE);
}

static void render()
{
    g_language = xj380_read_language();
    xapi_GetWindowSize(g_window, &g_width, &g_height);
    clamp_scroll();
    xapi_DrawRect(g_window, 0, 0, (UINT32)g_width - 1, (UINT32)g_height - 1, COLOR_BG, true);
    xapi_DrawRect(g_window, 0, 0, (UINT32)g_width - 1, 56, COLOR_HEADER, true);
    const char *title = taskmgr_tr("taskmgr.task_manager");
    int title_width = xtext_metrics(XTEXT_FONT_UI, 12, title).advance_x;
    if (title_width > 230) title_width = 230;
    xtext_draw_ui_rect(g_window, 20, 8, title_width, 40, title, 12, 0xffffffff, XTEXT_ALIGN_LEFT, 10);

    char summary[256];
    char count_text[24];
    uint64_to_string(g_task_count, count_text, sizeof(count_text));
    if (g_tab == TASKS_TAB)
    {
        snprintf(summary, sizeof(summary), "%s%s%s", taskmgr_tr("taskmgr.threads"), count_text,
                 taskmgr_tr("taskmgr.select_an_app_row_to_end_it"));
    }
    else
    {
        snprintf(summary, sizeof(summary), "%s", taskmgr_tr("taskmgr.system_performance"));
    }
    int summary_x = 20 + title_width + 20;
    int summary_right = g_tab == TASKS_TAB ? (int)g_width - 252 : (int)g_width - 20;
    xtext_draw_ui_wrapped_rect(g_window, summary_x, 4, summary_right - summary_x, 48,
                               summary, 10, 0xdce6f2ff, 8);

    if (g_tab == TASKS_TAB)
    {
        draw_button((int)g_width - 240, 16, (int)g_width - 156, 42, taskmgr_tr("taskmgr.refresh"), COLOR_PRIMARY);
        draw_button((int)g_width - 144, 16, (int)g_width - 24, 42, taskmgr_tr("taskmgr.end_process"),
                    selected_process_can_end() ? COLOR_DANGER : COLOR_DISABLED);
    }

    draw_tabs();
    if (g_tab == PERFORMANCE_TAB)
    {
        render_performance();
        xtext_draw_mono_row(g_window, 20, (int)g_height - 48, 48, g_status, COLOR_MUTED);
        xapi_RefreshWindow(g_window);
        g_need_redraw = false;
        return;
    }

    xapi_DrawRect(g_window, 18, 102, (UINT32)g_width - 18, (UINT32)g_height - 48, COLOR_PANEL, true);
    xapi_DrawRect(g_window, 18, 102, (UINT32)g_width - 18, (UINT32)g_height - 48, COLOR_LINE, false);

    xapi_DrawMonoTextTop(g_window, 26, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10), (char *)"PID", COLOR_MUTED);
    xapi_DrawMonoTextTop(g_window, 72, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10), (char *)"TID", COLOR_MUTED);
    xapi_DrawMonoTextTop(g_window, 122, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10), taskmgr_tr("taskmgr.process"), COLOR_MUTED);
    xapi_DrawMonoTextTop(g_window, 266, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10), taskmgr_tr("taskmgr.thread"), COLOR_MUTED);
    xapi_DrawMonoTextTop(g_window, 410, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10), taskmgr_tr("taskmgr.p_state"), COLOR_MUTED);
    xapi_DrawMonoTextTop(g_window, 494, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10), taskmgr_tr("taskmgr.t_state"), COLOR_MUTED);
    xapi_DrawMonoTextTop(g_window, 578, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10), taskmgr_tr("taskmgr.level"), COLOR_MUTED);
    xapi_DrawMonoTextTop(g_window, 642, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10), taskmgr_tr("taskmgr.th"), COLOR_MUTED);
    xapi_DrawMonoTextTop(g_window, 702, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10), taskmgr_tr("taskmgr.win"), COLOR_MUTED);
    xtext_draw_ui_rect(g_window, 754, 102, 42, 24, taskmgr_tr("taskmgr.mem"), 10, COLOR_MUTED,
                       XTEXT_ALIGN_LEFT, 8);
    if (g_sort_mode == TASK_SORT_MEMORY_DESC || g_sort_mode == TASK_SORT_MEMORY_ASC)
        xapi_DrawMonoTextTop(g_window, 796, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10),
                        g_sort_mode == TASK_SORT_MEMORY_DESC ? (char *)"v" : (char *)"^", COLOR_PRIMARY);
    xapi_DrawMonoTextTop(g_window, 806, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10), (char *)"CPU%", COLOR_MUTED);
    if (g_sort_mode == TASK_SORT_CPU_DESC || g_sort_mode == TASK_SORT_CPU_ASC)
        xapi_DrawMonoTextTop(g_window, 798, xtext_reference_y(102, 24, XTEXT_FONT_MONO, 10),
                        g_sort_mode == TASK_SORT_CPU_DESC ? (char *)"v" : (char *)"^", COLOR_PRIMARY);
    xapi_DrawLine(g_window, 18, 125, (UINT32)g_width - 18, 125, COLOR_LINE);

    int visible_rows = ((int)g_height - TASKMGR_TABLE_Y - 56) / TASKMGR_ROW_H;
    if (visible_rows < 1) visible_rows = 1;
    int visible = (int)g_task_count - g_scroll_top;
    if (visible > visible_rows) visible = visible_rows;
    if (visible < 0) visible = 0;
    for (int row = 0; row < visible; ++row)
    {
        draw_task_row(row, g_scroll_top + row);
    }

    xtext_draw_mono_row(g_window, 20, (int)g_height - 48, 48, g_status, COLOR_MUTED);
    xapi_RefreshWindow(g_window);
    g_need_redraw = false;
}

static bool in_rect(UINT64 x, UINT64 y, int x1, int y1, int x2, int y2)
{
    return x >= (UINT64)x1 && x <= (UINT64)x2 && y >= (UINT64)y1 && y <= (UINT64)y2;
}

static void end_selected_process()
{
    if (!selected_process_can_end())
    {
        g_language = xj380_read_language();
        set_status_text("taskmgr.select_an_app_process_first");
        g_need_redraw = true;
        return;
    }

    UINT64 pid = g_tasks[g_selected_index].pid;
    UINT64 ret = xapi_KillProcess(pid);
    char pid_text[24];
    uint64_to_string(pid, pid_text, sizeof(pid_text));

    if (ret == 0)
    {
        snprintf(g_status, sizeof(g_status), "%s%s.", taskmgr_tr("taskmgr.ended_pid"), pid_text);
        g_selected_index = -1;
        g_selected_pid = 0;
        g_selected_tid = 0;
    }
    else
    {
        snprintf(g_status, sizeof(g_status), "%s%s.", taskmgr_tr("taskmgr.failed_to_end_pid"), pid_text);
    }
    load_tasks();
    g_need_redraw = true;
}

static void taskmgr_MessagePrcor(UINT64 Type, UINT64 hData, UINT64 lData)
{
    switch (Type)
    {
    case MSG_LBUTTON:
        g_language = xj380_read_language();
        if (in_rect(hData, lData, 18, TASKMGR_TAB_Y, 18 + taskmgr_tab_width(TASKS_TAB),
                    TASKMGR_TAB_Y + TASKMGR_TAB_H))
        {
            g_tab = TASKS_TAB;
            g_need_redraw = true;
        }
        else if (in_rect(hData, lData, 18 + taskmgr_tab_width(TASKS_TAB), TASKMGR_TAB_Y,
                         18 + taskmgr_tab_width(TASKS_TAB) + taskmgr_tab_width(PERFORMANCE_TAB),
                         TASKMGR_TAB_Y + TASKMGR_TAB_H))
        {
            g_tab = PERFORMANCE_TAB;
            g_need_redraw = true;
        }
        else if (g_tab == TASKS_TAB && in_rect(hData, lData, (int)g_width - 240, 16, (int)g_width - 156, 42))
        {
            load_tasks();
            set_status_text("taskmgr.refreshed");
            g_need_redraw = true;
        }
        else if (g_tab == TASKS_TAB && in_rect(hData, lData, (int)g_width - 144, 16, (int)g_width - 24, 42))
        {
            end_selected_process();
        }
        else if (g_tab == TASKS_TAB && in_rect(hData, lData, 742, 102, 805, 125))
        {
            if (g_sort_mode == TASK_SORT_MEMORY_DESC) g_sort_mode = TASK_SORT_MEMORY_ASC;
            else if (g_sort_mode == TASK_SORT_MEMORY_ASC) g_sort_mode = TASK_SORT_NONE;
            else g_sort_mode = TASK_SORT_MEMORY_DESC;
            load_tasks();
            if (g_sort_mode == TASK_SORT_MEMORY_DESC)
                set_status_text("taskmgr.sorted_by_memory_usage_descending");
            else if (g_sort_mode == TASK_SORT_MEMORY_ASC)
                set_status_text("taskmgr.sorted_by_memory_usage_ascending");
            else
                set_status_text("taskmgr.restored_task_order");
            g_need_redraw = true;
        }
        else if (g_tab == TASKS_TAB && in_rect(hData, lData, 806, 102, (int)g_width - 18, 125))
        {
            if (g_sort_mode == TASK_SORT_CPU_DESC) g_sort_mode = TASK_SORT_CPU_ASC;
            else if (g_sort_mode == TASK_SORT_CPU_ASC) g_sort_mode = TASK_SORT_NONE;
            else g_sort_mode = TASK_SORT_CPU_DESC;
            load_tasks();
            if (g_sort_mode == TASK_SORT_CPU_DESC)
                set_status_text("taskmgr.sorted_by_cpu_usage_descending");
            else if (g_sort_mode == TASK_SORT_CPU_ASC)
                set_status_text("taskmgr.sorted_by_cpu_usage_ascending");
            else
                set_status_text("taskmgr.restored_task_order");
            g_need_redraw = true;
        }
        else if (g_tab == TASKS_TAB && lData >= TASKMGR_TABLE_Y && lData < g_height - 48)
        {
            int row = (int)(lData - TASKMGR_TABLE_Y) / TASKMGR_ROW_H;
            int index = g_scroll_top + row;
            if (index >= 0 && index < (int)g_task_count)
            {
                g_selected_index = index;
                g_selected_pid = g_tasks[index].pid;
                g_selected_tid = g_tasks[index].tid;
                char pid_text[24];
                uint64_to_string(g_selected_pid, pid_text, sizeof(pid_text));
                snprintf(g_status, sizeof(g_status), "%s%s.", taskmgr_tr("taskmgr.selected_pid"), pid_text);
                g_need_redraw = true;
            }
        }
        break;
    case MSG_ROLLER:
        if (g_tab == TASKS_TAB)
        {
            if ((int)hData > 0) g_scroll_top -= 3;
            else g_scroll_top += 3;
            clamp_scroll();
            g_need_redraw = true;
        }
        break;
    case MSG_RESIZE:
        g_width = hData;
        g_height = lData;
        clamp_scroll();
        g_need_redraw = true;
        break;
    default:
        break;
    }
}

static int taskmgr_main_impl(int argc, char *argv[], char *envp[])
{
    (void)argc;
    (void)argv;
    (void)envp;

    XWINDOW window;
    g_language = xj380_read_language();
    set_status_text("taskmgr.ready");
    window.title = taskmgr_tr("taskmgr.task_manager");
    window.width = TASKMGR_WIDTH;
    window.height = TASKMGR_HEIGHT;
    window.sets = XWIN_NORMAL | XWIN_SUPPORT_RESIZEABLE;
    xapi_CreateWindow(&g_window, &window);
    xapi_SetIcon(g_window, "/system/resources/icon/unknowexe.png");
    SetMsgPrcor(g_window, taskmgr_MessagePrcor);

    load_tasks();
    sample_system_stats();
    render();

    int task_tick = 0;
    int stats_tick = 0;
    while (true)
    {
        if (g_need_redraw) render();
        xapi_Sleep(100);
        task_tick++;
        stats_tick++;
        if (task_tick >= 15)
        {
            load_tasks();
            if (g_tab == TASKS_TAB) g_need_redraw = true;
            task_tick = 0;
        }
        if (stats_tick >= 10)
        {
            sample_system_stats();
            if (g_tab == PERFORMANCE_TAB) g_need_redraw = true;
            stats_tick = 0;
        }
        __asm__ __volatile__("pause");
    }
}

extern "C" int taskmgr_main_cpp(int argc, char *argv[], char *envp[]) asm("_Z4mainiPPcS0_");
extern "C" int taskmgr_main_cpp(int argc, char *argv[], char *envp[])
{
    return taskmgr_main_impl(argc, argv, envp);
}
