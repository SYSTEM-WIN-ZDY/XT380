#include <xtext_layout.h>
#include <x3api.h>
#include <xj380_i18n.h>
#include <xposix/time.h>
#include <krlibc.h>

#define CLOCK_WIDTH 720
#define CLOCK_HEIGHT 520
#define CLOCK_HEADER_HEIGHT 62
#define ALARM_TAB_LEFT 120
#define ALARM_TAB_RIGHT 216
#define STOPWATCH_TAB_RIGHT 322
#define MAX_ALARMS 8
#define MAX_LAPS 5
#define EVENT_CAPACITY 64
#define ALARM_STORAGE_MAGIC 0x58434c4bU
#define ALARM_STORAGE_VERSION 1U

static const UINT32 COLOR_BG = 0xf4f7fbff;
static const UINT32 COLOR_HEADER = 0x243447ff;
static const UINT32 COLOR_PANEL = 0xffffffff;
static const UINT32 COLOR_LINE = 0xd9e1eaff;
static const UINT32 COLOR_TEXT = 0x152231ff;
static const UINT32 COLOR_MUTED = 0x617184ff;
static const UINT32 COLOR_PRIMARY = 0x1769e0ff;
static const UINT32 COLOR_SUCCESS = 0x16845bff;
static const UINT32 COLOR_WARNING = 0xd17a00ff;
static const UINT32 COLOR_DANGER = 0xb42318ff;

struct Alarm
{
    UINT8 enabled;
    UINT8 hour;
    UINT8 minute;
    UINT8 repeat_mask;
};

struct AlarmStorage
{
    UINT32 magic;
    UINT32 version;
    UINT32 count;
    Alarm alarms[MAX_ALARMS];
};

struct UiEvent
{
    UINT64 type;
    UINT64 high;
    UINT64 low;
};

static HDLE g_window;
static UINT64 g_width = CLOCK_WIDTH;
static UINT64 g_height = CLOCK_HEIGHT;
static int g_language = XJ380_LANGUAGE_ZH_CN;
static int g_tab = 0;
static Alarm g_alarms[MAX_ALARMS];
static int g_alarm_count = 0;
static int g_edit_index = -1;
static int g_edit_hour = 7;
static int g_edit_minute = 0;
static UINT8 g_edit_repeat_mask = 0x7f;
static bool g_alarm_ringing = false;
static int g_ringing_count = 0;
static char g_ringing_time[8] = "";
static UINT64 g_stopwatch_started = 0;
static UINT64 g_stopwatch_accumulated = 0;
static bool g_stopwatch_running = false;
static UINT64 g_lap_total[MAX_LAPS];
static UINT64 g_lap_split[MAX_LAPS];
static int g_lap_count = 0;
static UINT64 g_last_lap_ms = 0;
static volatile UINT32 g_need_redraw = 1;
static long long g_last_alarm_minute = -1;
static char g_status[160] = "";
static UiEvent g_events[EVENT_CAPACITY];
static volatile UINT32 g_event_read = 0;
static volatile UINT32 g_event_write = 0;
static volatile UINT32 g_dismiss_requested = 0;
static XAudioHandle g_tone_stream = 0;
static bool g_tone_started = false;
static UINT64 g_next_audio_write = 0;
static int16_t g_tone_samples[4096];

static char *tr(const char *key)
{
    return (char *)xapi_Translate(g_language, key, NULL);
}

static void redraw()
{
    __atomic_store_n(&g_need_redraw, 1, __ATOMIC_RELEASE);
}

static void status(const char *key)
{
    strncpy(g_status, tr(key), sizeof(g_status) - 1);
    g_status[sizeof(g_status) - 1] = '\0';
    redraw();
}

static void two_digits(char *out, int value)
{
    out[0] = (char)('0' + value / 10);
    out[1] = (char)('0' + value % 10);
    out[2] = '\0';
}

static void format_hhmm(char *out, int hour, int minute)
{
    char hh[3], mm[3];
    two_digits(hh, hour);
    two_digits(mm, minute);
    out[0] = hh[0]; out[1] = hh[1]; out[2] = ':'; out[3] = mm[0]; out[4] = mm[1]; out[5] = '\0';
}

static void append_text(char *out, size_t capacity, const char *text)
{
    size_t used = strlen(out);
    if (used >= capacity) return;
    size_t available = capacity - used - 1;
    size_t length = strlen(text);
    if (length > available) length = available;
    memcpy(out + used, text, length);
    out[used + length] = '\0';
}

static void current_user_path(char *path, size_t size)
{
    UserInfo user;
    memset(&user, 0, sizeof(user));
    xapi_GetCurrentUser(&user);
    if (user.name[0] == '\0') strncpy(user.name, "Root", sizeof(user.name) - 1);
    snprintf(path, size, "/users/%s/alarmclock.dat", user.name);
}

static bool g_storage_loaded;

static bool save_alarms()
{
    if (!g_storage_loaded)
    {
        status("alarmclock.existing_alarms_are_unavailable_overwriting_was_prevented");
        return false;
    }
    char path[256];
    current_user_path(path, sizeof(path));
    AlarmStorage data;
    memset(&data, 0, sizeof(data));
    data.magic = ALARM_STORAGE_MAGIC;
    data.version = ALARM_STORAGE_VERSION;
    data.count = (UINT32)g_alarm_count;
    memcpy(data.alarms, g_alarms, sizeof(g_alarms));

    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0)
    {
        status("alarmclock.cannot_save_alarms_check_user_directory_access_nv");
        return false;
    }
    size_t written = 0;
    while (written < sizeof(data))
    {
        ssize_t amount = write(fd, (const char *)&data + written, sizeof(data) - written);
        if (amount <= 0) break;
        written += (size_t)amount;
    }
    if (written == sizeof(data)) fsync(fd);
    close(fd);
    if (written != sizeof(data))
    {
        status("alarmclock.could_not_write_alarms");
        return false;
    }
    return true;
}

static void load_alarms()
{
    memset(g_alarms, 0, sizeof(g_alarms));
    g_alarm_count = 0;
    char path[256];
    current_user_path(path, sizeof(path));
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0)
    {
        g_storage_loaded = errno == ENOENT;
        if (!g_storage_loaded)
            status("alarmclock.cannot_load_saved_alarms_saving_can_retry_access");
        return;
    }

    AlarmStorage data;
    memset(&data, 0, sizeof(data));
    ssize_t got = read(fd, &data, sizeof(data));
    close(fd);
    if (got != (ssize_t)sizeof(data) || data.magic != ALARM_STORAGE_MAGIC ||
        data.version != ALARM_STORAGE_VERSION || data.count > MAX_ALARMS) return;

    g_storage_loaded = true;
    for (UINT32 i = 0; i < data.count; ++i)
    {
        Alarm alarm = data.alarms[i];
        if (alarm.hour > 23 || alarm.minute > 59 || alarm.repeat_mask > 0x7f) continue;
        alarm.enabled = alarm.enabled ? 1 : 0;
        g_alarms[g_alarm_count++] = alarm;
    }
}

static bool prepare_alarm_edit()
{
    char path[256];
    current_user_path(path, sizeof(path));
    if (xj380_ensure_file_access(path, XFA_READ | XFA_WRITE | XFA_CREATE) < 0)
    {
        status("alarmclock.save_permission_denied_existing_alarms_were_kept");
        return false;
    }
    // If startup access was denied, load the old list before applying an edit.
    // Granting access later must never replace unread alarms with an empty list.
    if (!g_storage_loaded) load_alarms();
    if (!g_storage_loaded)
        status("alarmclock.saved_alarms_cannot_be_read_operation_cancelled");
    return g_storage_loaded;
}

static UINT64 monotonic_ns()
{
    struct timespec now = {};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (UINT64)now.tv_sec * 1000000000ULL + (UINT64)now.tv_nsec;
}

static UINT64 stopwatch_ms()
{
    UINT64 elapsed = g_stopwatch_accumulated;
    if (g_stopwatch_running)
    {
        UINT64 now = monotonic_ns();
        if (now >= g_stopwatch_started) elapsed += (now - g_stopwatch_started) / 1000000ULL;
    }
    return elapsed;
}

static bool audio_open()
{
    if (g_tone_stream) return true;
    XAudioDesc desc = {};
    desc.size = sizeof(desc);
    desc.version = XAUDIO_ABI_VERSION;
    desc.direction = XAUDIO_PLAYBACK;
    desc.format = XAUDIO_S16_LE;
    desc.sample_rate = 22050;
    desc.channels = 1;
    if (xapi_AudioOpen(&desc, &g_tone_stream) < 0)
    {
        g_tone_stream = 0;
        return false;
    }
    xapi_AudioSetVolume(g_tone_stream, XAUDIO_VOLUME_ONE);
    g_tone_started = false;
    return true;
}

static void stop_alarm_audio()
{
    if (!g_tone_stream) return;
    xapi_AudioControl(g_tone_stream, XAUDIO_STOP);
    xapi_AudioClose(g_tone_stream);
    g_tone_stream = 0;
    g_tone_started = false;
}

static void pump_alarm_audio(UINT64 now)
{
    if (!g_alarm_ringing) { stop_alarm_audio(); return; }
    if (now < g_next_audio_write) return;
    if (!audio_open())
    {
        g_next_audio_write = now + 2000000000ULL;
        return;
    }

    XAudioStatus status_info = {};
    status_info.size = sizeof(status_info);
    status_info.version = XAUDIO_ABI_VERSION;
    if (xapi_AudioQuery(g_tone_stream, &status_info) == 0 && status_info.pending_frames > 6144)
    {
        g_next_audio_write = now + 30000000ULL;
        return;
    }

    for (unsigned i = 0; i < sizeof(g_tone_samples) / sizeof(g_tone_samples[0]); ++i)
    {
        unsigned segment = i / 2205;
        unsigned frequency = (segment & 1) ? 660 : 880;
        unsigned period = 22050 / frequency;
        unsigned phase = i % period;
        int sample = phase < period / 2 ? 7600 : -7600;
        unsigned within = i % 2205;
        if (within < 80) sample = sample * (int)within / 80;
        else if (within > 2125) sample = sample * (int)(2205 - within) / 80;
        g_tone_samples[i] = (int16_t)sample;
    }

    XAudioResult written = xapi_AudioWrite(g_tone_stream, g_tone_samples,
                                           (XAudioU32)(sizeof(g_tone_samples) / sizeof(g_tone_samples[0])), 0);
    if (written > 0)
    {
        if (!g_tone_started)
        {
            if (xapi_AudioControl(g_tone_stream, XAUDIO_START) == 0) g_tone_started = true;
        }
        g_next_audio_write = now + 30000000ULL;
    }
    else g_next_audio_write = now + 100000000ULL;
}

static void notify_alarm()
{
    char text[128];
    if (g_ringing_count > 1)
        snprintf(text, sizeof(text), "%s %s  (%d)", tr("alarmclock.alarm_time_reached"), g_ringing_time,
                 g_ringing_count);
    else
        snprintf(text, sizeof(text), "%s %s", tr("alarmclock.alarm_time_reached"), g_ringing_time);

    XApiNotificationRequest req;
    memset(&req, 0, sizeof(req));
    req.key = 0x414c41524d000001ULL;
    req.title = tr("alarmclock.alarm");
    req.text = text;
    req.builtin_icon = XNOTIFY_ICON_WARNING;
    req.action0_text = tr("alarmclock.dismiss");
    req.action0_id = 1;
    xapi_SendNotification(&req);
}

static long long minute_key(const TimeType *tm)
{
    return (((((long long)tm->tm_year * 13 + tm->tm_mon) * 32 + tm->tm_mday) * 24 + tm->tm_hour) * 60 + tm->tm_min);
}

static void check_alarms()
{
    TimeType tm;
    memset(&tm, 0, sizeof(tm));
    xapi_GetTimeX(&tm);
    if (tm.tm_hour < 0 || tm.tm_hour > 23 || tm.tm_min < 0 || tm.tm_min > 59 || tm.tm_mday < 1) return;

    long long key = minute_key(&tm);
    if (key == g_last_alarm_minute) return;
    g_last_alarm_minute = key;

    int newly_ringing = 0;
    bool changed = false;
    for (int i = 0; i < g_alarm_count; ++i)
    {
        Alarm *alarm = &g_alarms[i];
        if (!alarm->enabled || alarm->hour != tm.tm_hour || alarm->minute != tm.tm_min) continue;
        if (alarm->repeat_mask != 0)
        {
            if (tm.tm_wday < 1 || tm.tm_wday > 7 || !(alarm->repeat_mask & (1U << (tm.tm_wday - 1)))) continue;
        }
        ++newly_ringing;
        if (!alarm->repeat_mask)
        {
            alarm->enabled = 0;
            changed = true;
        }
    }
    if (!newly_ringing) return;

    g_alarm_ringing = true;
    g_ringing_count += newly_ringing;
    format_hhmm(g_ringing_time, tm.tm_hour, tm.tm_min);
    g_next_audio_write = 0;
    if (changed) save_alarms();
    notify_alarm();
    redraw();
}

static bool inside(int x, int y, int x1, int y1, int x2, int y2)
{
    return x >= x1 && x < x2 && y >= y1 && y < y2;
}

static void draw_button(int x1, int y1, int x2, int y2, const char *label, UINT32 color)
{
    xapi_DrawRect(g_window, x1, y1, x2, y2, color, true);
    xtext_draw_ui_rect(g_window, x1 + 4, y1, x2 - x1 - 7, y2 - y1 + 1,
                       label, 11, 0xffffffff, XTEXT_ALIGN_CENTER, 9);
}

static void draw_panel(int x1, int y1, int x2, int y2)
{
    xapi_DrawRect(g_window, x1, y1, x2, y2, COLOR_PANEL, true);
    xapi_DrawRect(g_window, x1, y1, x2, y1, COLOR_LINE, true);
    xapi_DrawRect(g_window, x1, y2, x2, y2, COLOR_LINE, true);
    xapi_DrawRect(g_window, x1, y1, x1, y2, COLOR_LINE, true);
    xapi_DrawRect(g_window, x2, y1, x2, y2, COLOR_LINE, true);
}

static void render_header()
{
    xapi_DrawRect(g_window, 0, 0, (UINT32)g_width - 1, CLOCK_HEADER_HEIGHT - 1, COLOR_HEADER, true);
    xtext_draw_mono_row(g_window, 24, 0, CLOCK_HEADER_HEIGHT, tr("alarmclock.clock"), 0xffffffff);
    xtext_draw_mono_rect(g_window, ALARM_TAB_LEFT, 0, ALARM_TAB_RIGHT - ALARM_TAB_LEFT,
                          CLOCK_HEADER_HEIGHT, tr("alarmclock.alarms"), g_tab == 0 ? 0x8bd4ffff : 0xc0ccd8ff);
    xtext_draw_mono_rect(g_window, ALARM_TAB_RIGHT, 0, STOPWATCH_TAB_RIGHT - ALARM_TAB_RIGHT,
                          CLOCK_HEADER_HEIGHT, tr("alarmclock.stopwatch"), g_tab == 1 ? 0x8bd4ffff : 0xc0ccd8ff);
    int underline_left = g_tab == 0 ? ALARM_TAB_LEFT : ALARM_TAB_RIGHT;
    int underline_right = g_tab == 0 ? ALARM_TAB_RIGHT : STOPWATCH_TAB_RIGHT;
    xapi_DrawRect(g_window, underline_left + 4, CLOCK_HEADER_HEIGHT - 7,
                  underline_right - 4, CLOCK_HEADER_HEIGHT - 4, COLOR_PRIMARY, true);
    if (g_alarm_ringing)
    {
        char label[48];
        snprintf(label, sizeof(label), "%s  %s", tr("alarmclock.ringing"), g_ringing_time);
        xapi_DrawMonoTextTop(g_window, 410, 24, label, 0xffd39cff);
        draw_button(566, 14, 696, 48, tr("alarmclock.dismiss"), COLOR_DANGER);
    }
}

static const char *weekday_label(int day)
{
    static const char *keys[] = {
        "alarmclock.weekday_su", "alarmclock.weekday_mo", "alarmclock.weekday_tu", "alarmclock.weekday_we",
        "alarmclock.weekday_th", "alarmclock.weekday_fr", "alarmclock.weekday_sa"
    };
    return tr(keys[day]);
}

static void repeat_description(UINT8 mask, char *out, size_t capacity)
{
    out[0] = '\0';
    if (!mask)
    {
        strncpy(out, tr("alarmclock.once"), capacity - 1);
        out[capacity - 1] = '\0';
        return;
    }
    if (mask == 0x7f)
    {
        strncpy(out, tr("alarmclock.every_day"), capacity - 1);
        out[capacity - 1] = '\0';
        return;
    }
    for (int day = 0; day < 7; ++day)
    {
        if (!(mask & (1U << day))) continue;
        if (out[0]) append_text(out, capacity, tr("alarmclock.repeat_separator"));
        append_text(out, capacity, weekday_label(day));
    }
}

static void render_alarm_tab()
{
    TimeType tm;
    memset(&tm, 0, sizeof(tm));
    xapi_GetTimeX(&tm);
    char current[8];
    format_hhmm(current, tm.tm_hour, tm.tm_min);
    xtext_draw_ui_row(g_window, 30, 62, 74, current, 38, COLOR_TEXT);
    char now_info[96];
    snprintf(now_info, sizeof(now_info), "%s  %02d:%02d:%02d", tr("alarmclock.current_time"),
             tm.tm_hour, tm.tm_min, tm.tm_sec);
    int info_x = 30 + xtext_metrics(XTEXT_FONT_UI, 38, current).advance_x + 16;
    xtext_draw_mono_row(g_window, info_x, 62, 74, now_info, COLOR_MUTED);

    draw_panel(22, 136, 294, 480);
    xapi_DrawMonoTextTop(g_window, 40, 154,
                    g_edit_index >= 0 ? tr("alarmclock.edit_alarm") : tr("alarmclock.new_alarm"), COLOR_TEXT);
    char edit_time[8];
    format_hhmm(edit_time, g_edit_hour, g_edit_minute);
    xapi_DrawTextInRect(g_window, 34, 180, 248, 44, edit_time, 34, COLOR_PRIMARY);
    draw_button(35, 232, 88, 260, tr("alarmclock.hour_decrease"), COLOR_PRIMARY);
    draw_button(96, 232, 149, 260, tr("alarmclock.hour_increase"), COLOR_PRIMARY);
    draw_button(168, 232, 221, 260, tr("alarmclock.minute_decrease"), COLOR_PRIMARY);
    draw_button(229, 232, 282, 260, tr("alarmclock.minute_increase"), COLOR_PRIMARY);
    xtext_draw_ui_wrapped_rect(g_window, 40, 262, 240, 36,
                               tr("alarmclock.repeat_days_none_once"), 10, COLOR_MUTED, 8);
    for (int day = 0; day < 7; ++day)
    {
        int x = 34 + day * 36;
        bool selected = (g_edit_repeat_mask & (1U << day)) != 0;
        draw_button(x, 300, x + 32, 330, weekday_label(day), selected ? COLOR_PRIMARY : 0xa9b2bdff);
    }
    if (g_edit_index >= 0)
    {
        draw_button(38, 352, 184, 390, tr("alarmclock.save_changes"), COLOR_SUCCESS);
        draw_button(192, 352, 278, 390, tr("alarmclock.cancel"), COLOR_MUTED);
    }
    else
        draw_button(38, 352, 278, 390, tr("alarmclock.add_alarm"), COLOR_SUCCESS);
    xtext_draw_ui_wrapped_rect(g_window, 40, 404, 240, 64,
                               tr("alarmclock.up_to_8_alarms_are_saved"), 10, COLOR_MUTED, 9);

    draw_panel(310, 136, 698, 480);
    xapi_DrawMonoTextTop(g_window, 328, 154, tr("alarmclock.saved_alarms"), COLOR_TEXT);
    if (g_alarm_count == 0)
        xapi_DrawMonoTextTop(g_window, 328, 190, tr("alarmclock.no_alarms_yet"), COLOR_MUTED);
    for (int i = 0; i < g_alarm_count; ++i)
    {
        int y = 180 + i * 36;
        if (y + 33 > 472) break;
        if (g_alarm_ringing) xapi_DrawRect(g_window, 320, y, 688, y + 32, (i & 1) ? 0xfff7f4ff : 0xffefebff, true);
        char time_text[8];
        format_hhmm(time_text, g_alarms[i].hour, g_alarms[i].minute);
        xtext_draw_ui_row(g_window, 328, y, 32, time_text, 20, COLOR_TEXT);
        char repeat[56];
        repeat_description(g_alarms[i].repeat_mask, repeat, sizeof(repeat));
        XTextStyle repeat_style = xtext_style(XTEXT_FONT_MONO, 10, XTEXT_ANCHOR_REFERENCE);
        int repeat_x = 328 + xtext_metrics(XTEXT_FONT_UI, 20, time_text).advance_x + 12;
        XTextRect repeat_clip = {repeat_x, y, 520 - repeat_x, 32};
        xapi_DrawTextEx(g_window, repeat_x, xtext_reference_y(y, 32, XTEXT_FONT_MONO, 10),
                        repeat, &repeat_style, COLOR_MUTED, &repeat_clip);
        draw_button(528, y + 4, 600, y + 28, g_alarms[i].enabled ? tr("alarmclock.on") : tr("alarmclock.off"),
                    g_alarms[i].enabled ? COLOR_SUCCESS : COLOR_MUTED);
        draw_button(610, y + 4, 686, y + 28, tr("alarmclock.delete"), COLOR_DANGER);
        xapi_DrawLine(g_window, 322, y + 32, 686, y + 32, COLOR_LINE);
    }
}

static void format_elapsed(char *out, size_t capacity, UINT64 milliseconds)
{
    UINT64 hours = milliseconds / 3600000ULL;
    UINT64 minutes = (milliseconds / 60000ULL) % 60ULL;
    UINT64 seconds = (milliseconds / 1000ULL) % 60ULL;
    UINT64 centiseconds = (milliseconds / 10ULL) % 100ULL;
    snprintf(out, capacity, tr("alarmclock.elapsed_format"), (unsigned long long)hours,
             (unsigned long long)minutes, (unsigned long long)seconds, (unsigned long long)centiseconds);
}

static void render_stopwatch_tab()
{
    draw_panel(22, 78, 698, 480);
    char elapsed[48];
    format_elapsed(elapsed, sizeof(elapsed), stopwatch_ms());
    xapi_DrawTextInRect(g_window, 42, 96, 636, 82, elapsed, 42, COLOR_TEXT);
    xtext_draw_mono_rect(g_window, 42, 178, 636, 34,
                          g_stopwatch_running ? tr("alarmclock.running") : tr("alarmclock.paused"),
                          g_stopwatch_running ? COLOR_SUCCESS : COLOR_MUTED);

    draw_button(80, 224, 220, 262, g_stopwatch_running ? tr("alarmclock.pause") : tr("alarmclock.start"), COLOR_PRIMARY);
    draw_button(290, 224, 430, 262, tr("alarmclock.lap"), COLOR_SUCCESS);
    draw_button(500, 224, 640, 262, tr("alarmclock.reset"), COLOR_DANGER);
    xapi_DrawMonoTextTop(g_window, 42, 296, tr("alarmclock.laps"), COLOR_TEXT);
    for (int i = 0; i < g_lap_count; ++i)
    {
        int source = g_lap_count - 1 - i;
        char total[48], split[48], row[112];
        format_elapsed(total, sizeof(total), g_lap_total[source]);
        format_elapsed(split, sizeof(split), g_lap_split[source]);
        snprintf(row, sizeof(row), tr("alarmclock.lap_format"), g_lap_count - i, total, split);
        xapi_DrawMonoTextTop(g_window, 42, 326 + i * 26, row, COLOR_MUTED);
    }
}

static void render()
{
    g_language = xj380_read_language();
    xapi_GetWindowSize(g_window, &g_width, &g_height);
    xapi_DrawRect(g_window, 0, 0, (UINT32)g_width - 1, (UINT32)g_height - 1, COLOR_BG, true);
    render_header();
    if (g_tab == 0) render_alarm_tab(); else render_stopwatch_tab();
    xtext_draw_ui_wrapped_rect(g_window, 24, 480, (int)g_width - 48, (int)g_height - 480,
                               g_status, 10, COLOR_MUTED, 8);
    xapi_RefreshWindow(g_window);
    __atomic_store_n(&g_need_redraw, 0, __ATOMIC_RELEASE);
}

static void save_alarm_form()
{
    if (!prepare_alarm_edit()) return;
    Alarm previous[MAX_ALARMS];
    memcpy(previous, g_alarms, sizeof(previous));
    int previous_count = g_alarm_count, previous_edit = g_edit_index;
    if (g_edit_index < 0 && g_alarm_count >= MAX_ALARMS)
    {
        status("alarmclock.the_alarm_limit_has_been_reached");
        return;
    }
    Alarm *alarm;
    if (g_edit_index >= 0 && g_edit_index < g_alarm_count) alarm = &g_alarms[g_edit_index];
    else alarm = &g_alarms[g_alarm_count++];
    alarm->hour = (UINT8)g_edit_hour;
    alarm->minute = (UINT8)g_edit_minute;
    alarm->repeat_mask = g_edit_repeat_mask;
    alarm->enabled = 1;
    g_edit_index = -1;
    if (!save_alarms())
    {
        memcpy(g_alarms, previous, sizeof(previous));
        g_alarm_count = previous_count;
        g_edit_index = previous_edit;
        return;
    }
    char time_text[8], message[96];
    format_hhmm(time_text, alarm->hour, alarm->minute);
    snprintf(message, sizeof(message), "%s %s",
             tr("alarmclock.alarm_saved_for"), time_text);
    strncpy(g_status, message, sizeof(g_status) - 1);
    g_status[sizeof(g_status) - 1] = '\0';
    redraw();
}

static void delete_alarm(int index)
{
    if (!prepare_alarm_edit() || index < 0 || index >= g_alarm_count) return;
    Alarm previous[MAX_ALARMS];
    memcpy(previous, g_alarms, sizeof(previous));
    int previous_count = g_alarm_count, previous_edit = g_edit_index;
    if (g_edit_index == index) g_edit_index = -1;
    else if (g_edit_index > index) --g_edit_index;
    for (int i = index; i + 1 < g_alarm_count; ++i) g_alarms[i] = g_alarms[i + 1];
    memset(&g_alarms[--g_alarm_count], 0, sizeof(Alarm));
    if (save_alarms()) status("alarmclock.alarm_deleted");
    else
    {
        memcpy(g_alarms, previous, sizeof(previous));
        g_alarm_count = previous_count;
        g_edit_index = previous_edit;
    }
}

static void dismiss_alarm()
{
    if (!g_alarm_ringing) return;
    g_alarm_ringing = false;
    g_ringing_count = 0;
    stop_alarm_audio();
    status("alarmclock.alarm_dismissed");
}

static void add_lap()
{
    UINT64 total = stopwatch_ms();
    if (g_lap_count == MAX_LAPS)
    {
        for (int i = 0; i + 1 < MAX_LAPS; ++i)
        {
            g_lap_total[i] = g_lap_total[i + 1];
            g_lap_split[i] = g_lap_split[i + 1];
        }
        --g_lap_count;
    }
    g_lap_total[g_lap_count] = total;
    g_lap_split[g_lap_count] = total >= g_last_lap_ms ? total - g_last_lap_ms : 0;
    ++g_lap_count;
    g_last_lap_ms = total;
    redraw();
}

static void process_click(int x, int y)
{
    if (inside(x, y, ALARM_TAB_LEFT, 0, ALARM_TAB_RIGHT, CLOCK_HEADER_HEIGHT)) { g_tab = 0; redraw(); return; }
    if (inside(x, y, ALARM_TAB_RIGHT, 0, STOPWATCH_TAB_RIGHT, CLOCK_HEADER_HEIGHT)) { g_tab = 1; redraw(); return; }
    if (g_alarm_ringing && inside(x, y, 560, 10, 700, 55)) { dismiss_alarm(); return; }

    if (g_tab == 0)
    {
        if (inside(x, y, 30, 230, 92, 266)) g_edit_hour = (g_edit_hour + 23) % 24;
        else if (inside(x, y, 92, 230, 154, 266)) g_edit_hour = (g_edit_hour + 1) % 24;
        else if (inside(x, y, 160, 230, 224, 266)) g_edit_minute = (g_edit_minute + 59) % 60;
        else if (inside(x, y, 224, 230, 286, 266)) g_edit_minute = (g_edit_minute + 1) % 60;
        else if (inside(x, y, 30, 296, 288, 336))
        {
            int day = (x - 34) / 36;
            if (day >= 0 && day < 7) g_edit_repeat_mask ^= (UINT8)(1U << day);
        }
        else if (inside(x, y, 34, 350, 188, 394) && g_edit_index >= 0) { save_alarm_form(); return; }
        else if (inside(x, y, 190, 350, 282, 394) && g_edit_index >= 0)
        {
            g_edit_index = -1;
            status("alarmclock.edit_cancelled");
            return;
        }
        else if (inside(x, y, 34, 350, 282, 394) && g_edit_index < 0) { save_alarm_form(); return; }
        else
        {
            for (int i = 0; i < g_alarm_count; ++i)
            {
                int row = 180 + i * 36;
                if (!inside(x, y, 320, row, 690, row + 34)) continue;
                if (inside(x, y, 522, row, 604, row + 34))
                {
                    if (!prepare_alarm_edit() || i >= g_alarm_count) return;
                    g_alarms[i].enabled = !g_alarms[i].enabled;
                    if (save_alarms())
                        status(g_alarms[i].enabled ? "alarmclock.alarm_enabled" : "alarmclock.alarm_disabled");
                    else g_alarms[i].enabled = !g_alarms[i].enabled;
                }
                else if (inside(x, y, 604, row, 692, row + 34)) delete_alarm(i);
                else if (inside(x, y, 320, row, 522, row + 34))
                {
                    g_edit_index = i;
                    g_edit_hour = g_alarms[i].hour;
                    g_edit_minute = g_alarms[i].minute;
                    g_edit_repeat_mask = g_alarms[i].repeat_mask;
                    status("alarmclock.alarm_loaded_edit_its_time_and_repeat_days");
                }
                return;
            }
        }
        redraw();
    }
    else
    {
        if (inside(x, y, 72, 218, 228, 270))
        {
            if (g_stopwatch_running)
            {
                UINT64 now = monotonic_ns();
                if (now >= g_stopwatch_started) g_stopwatch_accumulated += (now - g_stopwatch_started) / 1000000ULL;
                g_stopwatch_running = false;
                status("alarmclock.stopwatch_paused");
            }
            else
            {
                g_stopwatch_started = monotonic_ns();
                g_stopwatch_running = true;
                status("alarmclock.stopwatch_started");
            }
            redraw();
        }
        else if (inside(x, y, 280, 218, 440, 270)) add_lap();
        else if (inside(x, y, 492, 218, 648, 270))
        {
            g_stopwatch_running = false;
            g_stopwatch_accumulated = 0;
            g_stopwatch_started = 0;
            g_lap_count = 0;
            g_last_lap_ms = 0;
            status("alarmclock.stopwatch_reset");
        }
    }
}

static void message_proc(UINT64 type, UINT64 high, UINT64 low)
{
    if (type != MSG_LBUTTON && type != MSG_RESIZE) return;
    UINT32 write = __atomic_load_n(&g_event_write, __ATOMIC_RELAXED);
    UINT32 next = (write + 1) % EVENT_CAPACITY;
    UINT32 read = __atomic_load_n(&g_event_read, __ATOMIC_ACQUIRE);
    if (next == read) return;
    g_events[write] = {type, high, low};
    __atomic_store_n(&g_event_write, next, __ATOMIC_RELEASE);
}

static void notification_proc(UINT64 notification_id, UINT64 action_id)
{
    (void)notification_id;
    if (action_id == 1) __atomic_store_n(&g_dismiss_requested, 1, __ATOMIC_RELEASE);
}

static void process_events()
{
    while (true)
    {
        UINT32 read = __atomic_load_n(&g_event_read, __ATOMIC_RELAXED);
        UINT32 write = __atomic_load_n(&g_event_write, __ATOMIC_ACQUIRE);
        if (read == write) break;
        UiEvent event = g_events[read];
        __atomic_store_n(&g_event_read, (read + 1) % EVENT_CAPACITY, __ATOMIC_RELEASE);
        if (event.type == MSG_LBUTTON) process_click((int)event.high, (int)event.low);
        else if (event.type == MSG_RESIZE) redraw();
    }
}

extern "C" int alarmclock_main_cpp(int argc, char *argv[], char *envp[]) asm("_Z4mainiPPcS0_");
extern "C" int alarmclock_main_cpp(int argc, char *argv[], char *envp[])
{
    (void)argc; (void)argv; (void)envp;
    g_language = xj380_read_language();
    strncpy(g_status, tr("alarmclock.ready"), sizeof(g_status) - 1);
    load_alarms();
    TimeType tm;
    memset(&tm, 0, sizeof(tm));
    xapi_GetTimeX(&tm);
    if (tm.tm_hour >= 0 && tm.tm_hour < 24 && tm.tm_min >= 0 && tm.tm_min < 60)
    {
        int next = tm.tm_min + 1;
        g_edit_hour = next == 60 ? (tm.tm_hour + 1) % 24 : tm.tm_hour;
        g_edit_minute = next % 60;
    }

    XWINDOW window = {};
    window.width = CLOCK_WIDTH;
    window.height = CLOCK_HEIGHT;
    window.title = tr("alarmclock.clock_stopwatch");
    window.sets = XWIN_NORMAL;
    xapi_CreateWindow(&g_window, &window);
    if (g_window == 0) return 1;
    SetMsgPrcor(g_window, message_proc);
    xapi_SetNotifyPrcor(notification_proc);
    render();

    while (true)
    {
        process_events();
        if (__atomic_exchange_n(&g_dismiss_requested, 0, __ATOMIC_ACQ_REL)) dismiss_alarm();
        check_alarms();
        pump_alarm_audio(monotonic_ns());
        if (g_stopwatch_running || __atomic_load_n(&g_need_redraw, __ATOMIC_ACQUIRE)) render();
        xapi_Sleep(g_stopwatch_running ? 30 : 100);
    }
    return 0;
}
