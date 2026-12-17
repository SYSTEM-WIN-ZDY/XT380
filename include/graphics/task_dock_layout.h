#pragma once

// Half-open rectangles are shared by painting and pointer hit testing.
struct TaskDockRect
{
    int x, y, width, height;

    bool contains(int px, int py) const
    {
        return px >= x && py >= y && px < x + width && py < y + height;
    }
};

constexpr int TASK_DOCK_ICON_SIZE = 64;
constexpr int TASK_DOCK_STEP = 80;
constexpr int TASK_DOCK_HEIGHT = 87;
constexpr int TASK_DOCK_PANEL_PADDING = 12;
constexpr int TASK_DOCK_PANEL_FOOTER = 28;

struct TaskDockLayout
{
    int right, top, capacity, visible, hidden;
    TaskDockRect overflow;
};

static inline TaskDockLayout task_dock_layout(int width, int height, int count, int first_x = 132)
{
    TaskDockLayout layout = {};
    // The 48px diagonal begins at 3/4 of the screen. Its pixels are background,
    // never additional icon capacity. Test the entire icon, not just its origin.
    layout.right = (int)((long long)width * 3 / 4);
    layout.top = height - TASK_DOCK_HEIGHT;
    int available = layout.right - first_x;
    if (available >= TASK_DOCK_ICON_SIZE)
        layout.capacity = 1 + (available - TASK_DOCK_ICON_SIZE) / TASK_DOCK_STEP;
    layout.visible = count < layout.capacity ? count : layout.capacity;
    if (count > layout.capacity)
    {
        layout.visible = layout.capacity > 0 ? layout.capacity - 1 : 0;
        layout.hidden = count - layout.visible;
        int x = first_x + layout.visible * TASK_DOCK_STEP;
        int size = TASK_DOCK_ICON_SIZE;
        // Keep a compact entry reachable even when less than one full slot fits.
        if (x + size > layout.right) size = layout.right - x;
        if (size <= 0)
        {
            size = layout.right < 24 ? layout.right : 24;
            x = layout.right - size;
        }
        layout.overflow = {x, layout.top, size, TASK_DOCK_HEIGHT};
    }
    return layout;
}

struct TaskDockPanel
{
    TaskDockRect rect;
    int columns, rows, page, pages, page_size, first, count;
};

static inline TaskDockPanel task_dock_panel(const TaskDockLayout &layout, int width, int page)
{
    TaskDockPanel panel = {};
    if (!layout.hidden) return panel;
    int columns = (width - 16 - 2 * TASK_DOCK_PANEL_PADDING) / TASK_DOCK_STEP;
    if (columns > 6) columns = 6;
    if (columns > layout.hidden) columns = layout.hidden;
    int rows = (layout.top - 8 - 32 - 2 * TASK_DOCK_PANEL_PADDING - TASK_DOCK_PANEL_FOOTER) / TASK_DOCK_STEP;
    if (columns <= 0 || rows <= 0) return panel;
    int needed = 1 + (layout.hidden - 1) / columns;
    if (rows > needed) rows = needed;
    panel.columns = columns;
    panel.rows = rows;
    panel.page_size = columns * rows;
    panel.pages = 1 + (layout.hidden - 1) / panel.page_size;
    panel.page = page < 0 ? 0 : (page < panel.pages ? page : panel.pages - 1);
    panel.first = layout.visible + panel.page * panel.page_size;
    panel.count = layout.hidden - panel.page * panel.page_size;
    if (panel.count > panel.page_size) panel.count = panel.page_size;
    int panel_width = columns * TASK_DOCK_STEP + 2 * TASK_DOCK_PANEL_PADDING;
    int panel_height = rows * TASK_DOCK_STEP + 2 * TASK_DOCK_PANEL_PADDING + TASK_DOCK_PANEL_FOOTER;
    int x = layout.overflow.x + layout.overflow.width - panel_width;
    if (x < 8) x = 8;
    if (x + panel_width > width - 8) x = width - 8 - panel_width;
    panel.rect = {x, layout.top - 8 - panel_height, panel_width, panel_height};
    return panel;
}

enum class TaskDockHitType
{
    None,
    Icon,
    Overflow,
    Panel,
    PreviousPage,
    NextPage,
};

struct TaskDockHit
{
    TaskDockHitType type;
    int index;
};

static inline TaskDockHit task_dock_hit(const TaskDockLayout &layout, const TaskDockPanel &panel,
                                      bool panel_open, int x, int y, int first_x = 132)
{
    if (panel_open && panel.rect.contains(x, y))
    {
        int px = x - panel.rect.x - TASK_DOCK_PANEL_PADDING;
        int py = y - panel.rect.y - TASK_DOCK_PANEL_PADDING;
        if (px >= 0 && px < panel.columns * TASK_DOCK_STEP && py >= 0 && py < panel.rows * TASK_DOCK_STEP)
        {
            int index = py / TASK_DOCK_STEP * panel.columns + px / TASK_DOCK_STEP;
            if (index < panel.count) return {TaskDockHitType::Icon, panel.first + index};
        }
        if (y >= panel.rect.y + panel.rect.height - TASK_DOCK_PANEL_FOOTER)
        {
            if (x < panel.rect.x + 48) return {TaskDockHitType::PreviousPage, -1};
            if (x >= panel.rect.x + panel.rect.width - 48) return {TaskDockHitType::NextPage, -1};
        }
        return {TaskDockHitType::Panel, -1};
    }
    if (layout.hidden && layout.overflow.contains(x, y)) return {TaskDockHitType::Overflow, -1};
    if (x >= first_x && x < layout.right && y >= layout.top && y < layout.top + TASK_DOCK_HEIGHT)
    {
        int index = (x - first_x) / TASK_DOCK_STEP;
        if (index < layout.visible && (x - first_x) % TASK_DOCK_STEP < TASK_DOCK_ICON_SIZE)
            return {TaskDockHitType::Icon, index};
    }
    return {TaskDockHitType::None, -1};
}
