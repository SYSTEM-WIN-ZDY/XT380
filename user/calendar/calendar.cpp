#include <xtext_layout.h>
#include <x3api.h>
#include <xj380_i18n.h>
#include <stdio.h>

static const UINT32 WINDOW_WIDTH = 620;
static const UINT32 WINDOW_HEIGHT = 460;
static const int GRID_X = 20;
static const int GRID_Y = 125;
static const int CELL_WIDTH = 83;
static const int CELL_HEIGHT = 43;
static const int BUTTON_Y = 52;
static const int BUTTON_HEIGHT = 27;
static const int HEADER_TITLE_HEIGHT = 44;
static const int GRID_PANEL_BOTTOM = 390;
static const unsigned QUEUE_SIZE = 16;

enum
{
    YEAR_MIN = 1,
    YEAR_MAX = 9999
};

enum CalendarButton
{
    YEAR_PREV = 0,
    MONTH_PREV = 1,
    TODAY = 2,
    MONTH_NEXT = 3,
    YEAR_NEXT = 4,
    BUTTON_COUNT = 5
};

struct Message
{
    UINT64 type;
    UINT64 x;
    UINT64 y;
};

static const int BUTTONS[BUTTON_COUNT][2] = {
    {328, 370}, {375, 410}, {416, 482}, {488, 523}, {528, 570}
};
static const UINT32 BLUE = 0x2868aaff;
static const UINT32 TEXT = 0x26374aff;
static const UINT32 GRID_LINE = 0xdce4efff;
static const char *MONTH_FORMAT_KEYS[12] = {
    "calendar.month_format_01", "calendar.month_format_02", "calendar.month_format_03",
    "calendar.month_format_04", "calendar.month_format_05", "calendar.month_format_06",
    "calendar.month_format_07", "calendar.month_format_08", "calendar.month_format_09",
    "calendar.month_format_10", "calendar.month_format_11", "calendar.month_format_12"
};
static const char *WEEKDAY_KEYS[7] = {
    "calendar.weekday_sun", "calendar.weekday_mon", "calendar.weekday_tue", "calendar.weekday_wed",
    "calendar.weekday_thu", "calendar.weekday_fri", "calendar.weekday_sat"
};

static HDLE g_window;
static bool g_running = true;
static bool g_dirty = true;
static int g_language;
static int g_year, g_month, g_selected_day;
static int g_today_year, g_today_month, g_today_day;
static Message g_queue[QUEUE_SIZE];
static unsigned g_read, g_write;

static char *tr(const char *key)
{
    return (char *)xapi_Translate(g_language, key, NULL);
}

static bool leap_year(int year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

static int days_in_month(int year, int month)
{
    static const int days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2 && leap_year(year)) return 29;
    return days[month - 1];
}

// Sunday is 0. This Gregorian calculation avoids libc struct tm assumptions.
static int weekday(int year, int month)
{
    static const int offsets[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (month < 3) year--;
    return (year + year / 4 - year / 100 + year / 400 + offsets[month - 1] + 1) % 7;
}

static void read_today(void)
{
    TimeType now = {};
    xapi_GetTimeX(&now);
    // XJ380 TimeType uses a full year and months numbered 1 through 12.
    g_today_year = now.tm_year;
    g_today_month = now.tm_mon;
    g_today_day = now.tm_mday;
    if (g_today_year < YEAR_MIN || g_today_year > YEAR_MAX) g_today_year = 2000;
    if (g_today_month < 1 || g_today_month > 12) g_today_month = 1;
    if (g_today_day < 1) g_today_day = 1;
    if (g_today_day > days_in_month(g_today_year, g_today_month))
        g_today_day = days_in_month(g_today_year, g_today_month);
}

static void set_month(int year, int month)
{
    if (year < YEAR_MIN || year > YEAR_MAX || month < 1 || month > 12) return;
    g_year = year;
    g_month = month;
    if (g_selected_day > days_in_month(g_year, g_month)) g_selected_day = days_in_month(g_year, g_month);
    g_dirty = true;
}

static void change_month(int amount)
{
    int year = g_year;
    int month = g_month + amount;
    if (month < 1) { year--; month = 12; }
    if (month > 12) { year++; month = 1; }
    set_month(year, month);
}

static void change_year(int amount)
{
    set_month(g_year + amount, g_month);
}

static void draw_button(int index, const char *label)
{
    int x1 = BUTTONS[index][0];
    int x2 = BUTTONS[index][1];
    xapi_DrawRect(g_window, x1, BUTTON_Y, x2, BUTTON_Y + BUTTON_HEIGHT, 0x1e548eff, true);
    xapi_DrawRect(g_window, x1, BUTTON_Y, x2, BUTTON_Y + BUTTON_HEIGHT, 0x8ab4dcff, false);
    xtext_draw_ui_rect(g_window, x1 + 3, BUTTON_Y, x2 - x1 - 6, BUTTON_HEIGHT,
                       label, 10, 0xffffffff, XTEXT_ALIGN_CENTER, 8);
}

static void draw_calendar(void)
{
    char text[80];
    xapi_DrawRect(g_window, 0, 0, WINDOW_WIDTH - 1, WINDOW_HEIGHT - 1, 0xf4f7fbff, true);
    xapi_DrawRect(g_window, 0, 0, WINDOW_WIDTH - 1, 91, BLUE, true);
    xtext_draw_ui_row(g_window, 22, 0, HEADER_TITLE_HEIGHT, tr("calendar.calendar"), 14, 0xffffffff);
    snprintf(text, sizeof(text), tr("calendar.today_04d_02d_02d"),
             g_today_year, g_today_month, g_today_day);
    xtext_draw_ui_row(g_window, 22, BUTTON_Y, BUTTON_HEIGHT, text, 10, 0xdceaffff);

    snprintf(text, sizeof(text), tr(MONTH_FORMAT_KEYS[g_month - 1]), g_year);
    xapi_DrawTextInRect(g_window, BUTTONS[0][0], 0, BUTTONS[4][1] - BUTTONS[0][0], HEADER_TITLE_HEIGHT,
                        text, 17, 0xffffffff);

    draw_button(0, tr("calendar.previous_year"));
    draw_button(1, tr("calendar.previous_month"));
    draw_button(2, tr("calendar.today"));
    draw_button(3, tr("calendar.next_month"));
    draw_button(4, tr("calendar.next_year"));

    xapi_DrawRect(g_window, 18, 101, 602, GRID_PANEL_BOTTOM, 0xffffffff, true);
    xapi_DrawRect(g_window, 18, 101, 602, GRID_PANEL_BOTTOM, GRID_LINE, false);
    for (int column = 0; column < 7; column++)
    {
        const char *label = tr(WEEKDAY_KEYS[column]);
        xapi_DrawTextInRect(g_window, GRID_X + column * CELL_WIDTH, 101, CELL_WIDTH, GRID_Y - 101,
                            (char *)label, 10, (column == 0 || column == 6) ? 0xc55a5aff : 0x718096ff);
    }

    int start = weekday(g_year, g_month);
    int month_days = days_in_month(g_year, g_month);
    for (int cell = 0; cell < 42; cell++)
    {
        int day = cell - start + 1;
        int row = cell / 7;
        int column = cell % 7;
        int x1 = GRID_X + column * CELL_WIDTH + 2;
        int y1 = GRID_Y + row * CELL_HEIGHT + 1;
        int x2 = GRID_X + (column + 1) * CELL_WIDTH - 2;
        int y2 = GRID_Y + (row + 1) * CELL_HEIGHT - 1;
        bool valid = day >= 1 && day <= month_days;
        bool selected = valid && day == g_selected_day;
        bool today = valid && g_year == g_today_year && g_month == g_today_month && day == g_today_day;
        UINT32 fill = selected ? 0x2f79c5ff : (today ? 0xe4f0ffff : 0xffffffff);
        UINT32 color = selected ? 0xffffffff : (column == 0 || column == 6 ? 0xc55a5aff : TEXT);

        xapi_DrawRect(g_window, x1, y1, x2, y2, fill, true);
        xapi_DrawRect(g_window, x1, y1, x2, y2, today && !selected ? 0x2f79c5ff : GRID_LINE, false);
        if (valid)
        {
            snprintf(text, sizeof(text), "%d", day);
            xapi_DrawTextInRect(g_window, x1, y1, x2 - x1, y2 - y1, text, 12, color);
        }
    }

    snprintf(text, sizeof(text), tr("calendar.selected_04d_02d_02d"),
             g_year, g_month, g_selected_day);
    xtext_draw_ui_row(g_window, 22, GRID_PANEL_BOTTOM, WINDOW_HEIGHT - GRID_PANEL_BOTTOM, text, 10, TEXT);
    xtext_draw_ui_wrapped_rect(g_window, 300, GRID_PANEL_BOTTOM, WINDOW_WIDTH - 322,
                               WINDOW_HEIGHT - GRID_PANEL_BOTTOM,
                               tr("calendar.arrows_change_month_year_home_today"), 9, 0x718096ff, 8);
    xapi_RefreshWindow(g_window);
    g_dirty = false;
}

static void click(int x, int y)
{
    if (y >= BUTTON_Y && y <= BUTTON_Y + BUTTON_HEIGHT)
    {
        for (int i = 0; i < BUTTON_COUNT; ++i)
        {
            if (x < BUTTONS[i][0] || x > BUTTONS[i][1]) continue;
            if (i == YEAR_PREV) change_year(-1);
            else if (i == MONTH_PREV) change_month(-1);
            else if (i == TODAY) { set_month(g_today_year, g_today_month); g_selected_day = g_today_day; }
            else if (i == MONTH_NEXT) change_month(1);
            else if (i == YEAR_NEXT) change_year(1);
            return;
        }
    }

    if (x < GRID_X || x >= GRID_X + 7 * CELL_WIDTH || y < GRID_Y || y >= GRID_Y + 6 * CELL_HEIGHT) return;
    int column = (x - GRID_X) / CELL_WIDTH;
    int row = (y - GRID_Y) / CELL_HEIGHT;
    int day = row * 7 + column - weekday(g_year, g_month) + 1;
    if (day >= 1 && day <= days_in_month(g_year, g_month))
    {
        g_selected_day = day;
        g_dirty = true;
    }
}

static void receive_message(UINT64 type, UINT64 x, UINT64 y)
{
    if (type != MSG_LBUTTON && type != MSG_KEYDOWN) return;
    unsigned write = __atomic_load_n(&g_write, __ATOMIC_RELAXED);
    unsigned next = (write + 1) % QUEUE_SIZE;
    if (next == __atomic_load_n(&g_read, __ATOMIC_ACQUIRE)) return;
    g_queue[write] = {type, x, y};
    __atomic_store_n(&g_write, next, __ATOMIC_RELEASE);
}

static bool pop_message(Message *message)
{
    unsigned read = __atomic_load_n(&g_read, __ATOMIC_RELAXED);
    if (read == __atomic_load_n(&g_write, __ATOMIC_ACQUIRE)) return false;
    *message = g_queue[read];
    __atomic_store_n(&g_read, (read + 1) % QUEUE_SIZE, __ATOMIC_RELEASE);
    return true;
}

int main(int argc, char *argv[], char *envp[])
{
    (void)argc;
    (void)argv;
    (void)envp;

    g_language = xj380_read_language();
    read_today();
    g_year = g_today_year;
    g_month = g_today_month;
    g_selected_day = g_today_day;

    XWINDOW window = {WINDOW_WIDTH, WINDOW_HEIGHT, tr("calendar.calendar"), XWIN_NORMAL};
    xapi_CreateWindow(&g_window, &window);
    if (g_window == 0) return 1;
    SetMsgPrcor(g_window, receive_message);

    while (g_running)
    {
        Message message;
        while (pop_message(&message))
        {
            if (message.type == MSG_LBUTTON)
                click((int)message.x, (int)message.y);
            else if (message.y == XKEY_ESC)
            {
                xapi_CloseWindow(g_window);
                g_running = false;
            }
            else if (message.y == XKEY_LEFT || message.y == XKEY_PAGE_UP) change_month(-1);
            else if (message.y == XKEY_RIGHT || message.y == XKEY_PAGE_DOWN) change_month(1);
            else if (message.y == XKEY_UP) change_year(1);
            else if (message.y == XKEY_DOWN) change_year(-1);
            else if (message.y == XKEY_HOME)
            {
                set_month(g_today_year, g_today_month);
                g_selected_day = g_today_day;
            }
        }
        if (g_dirty) draw_calendar();
        if (g_running) xapi_Sleep(20);
    }
    return 0;
}
