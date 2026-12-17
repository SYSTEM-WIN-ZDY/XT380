#include <errno.h>
#include <xi18n.h>
#include <xtext_layout.h>

namespace
{
constexpr int width = 664;
constexpr int height = 316;
constexpr size_t path_capacity = 1024;
constexpr XAudioU64 second = 1000000000ULL;
constexpr UINT64 poll_interval = 100000000ULL;

constexpr UINT32 background = 0x171b22ff;
constexpr UINT32 panel = 0x222a35ff;
constexpr UINT32 text = 0xf0f5faff;
constexpr UINT32 muted_text = 0xa9b7c7ff;
constexpr UINT32 disabled = 0x586476ff;
constexpr UINT32 accent = 0x67c8eaff;

struct Rect
{
    int x, y, w, h;

    bool contains(int px, int py) const { return px >= x && px < x + w && py >= y && py < y + h; }

    bool contains_slider(int px, int py) const { return Rect{x - 4, y, w + 9, h}.contains(px, py); }
};

constexpr Rect open_button = {24, 220, 106, 38};
constexpr Rect play_button = {140, 220, 106, 38};
constexpr Rect stop_button = {256, 220, 94, 38};
constexpr Rect progress_bar = {28, 146, 608, 28};
constexpr Rect volume_bar = {424, 225, 159, 28};

enum Damage
{
    Track = 1, Progress = 2, Transport = 4, Volume = 8, Status = 16,
    All = Track | Progress | Transport | Volume | Status,
};

enum Control { None, Open, Play, Stop, Seek, SetVolume };

struct Message
{
    UINT64 type, high, low;
};

static HDLE window;
static int language;
static XAudioPlayer player;
static XAudioPlayerStatus playback;
static UINT32 volume = XAUDIO_VOLUME_ONE;
static UINT32 applied_volume = XAUDIO_VOLUME_ONE;
static char current_path[path_capacity];
static char track_name[path_capacity];
static const char *notice;
static bool notice_is_error;
static unsigned damage = All;
static Control pressed;
static XAudioU64 seek_preview;
static bool ctrl;

// XAPI dispatches input on a separate thread. The main thread owns drawing
// and the player handle, including operations that can wait for file consent.
static Message messages[128];
static unsigned message_read, message_write;
static bool closing;

static char *tr(const char *key, const char *fallback)
{
    return const_cast<char *>(xapi_Translate(language, key, fallback));
}

static const char *basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static bool playing(UINT32 state)
{
    return state == XAUDIO_PLAYER_PLAYING || state == XAUDIO_PLAYER_DRAINING;
}

static bool can_play()
{
    return player && playback.state != XAUDIO_PLAYER_ERROR;
}

static bool can_seek()
{
    return can_play() && playback.duration_ns && playback.duration_ns != XAUDIO_DURATION_UNKNOWN;
}

static void fill(HDLE surface, Rect rect, UINT32 color)
{
    xapi_DrawRect(surface, rect.x, rect.y, rect.x + rect.w - 1, rect.y + rect.h - 1, color, true);
}

static void report(const char *message, bool error = false)
{
    notice = message;
    notice_is_error = error;
    damage |= Status;
}

static const char *status_text()
{
    if (notice) return notice;
    switch (playback.state)
    {
    case XAUDIO_PLAYER_PLAYING:
    case XAUDIO_PLAYER_DRAINING: return tr("audio_player.playing", "正在播放");
    case XAUDIO_PLAYER_PAUSED: return tr("audio_player.paused", "已暂停");
    case XAUDIO_PLAYER_COMPLETED: return tr("audio_player.completed", "播放完毕");
    case XAUDIO_PLAYER_READY: return tr("audio_player.ready", "就绪");
    default: return tr("audio_player.formats", "支持 MP3 和 PCM WAV");
    }
}

static XAudioU64 display_position()
{
    return pressed == Seek ? seek_preview : playback.position_ns;
}

static int slider_offset(XAudioU64 value, XAudioU64 total, int span)
{
    if (!total) return 0;
    if (value >= total) return span;
    return static_cast<int>(static_cast<double>(value) / total * span);
}

static XAudioU64 slider_value(Rect rect, int x, XAudioU64 total)
{
    int offset = x - rect.x;
    if (offset <= 0) return 0;
    if (offset >= rect.w) return total;
    return total / rect.w * offset + total % rect.w * offset / rect.w;
}

static void time_text(char (&out)[24], XAudioU64 ns)
{
    if (ns == XAUDIO_DURATION_UNKNOWN) { strcpy(out, "--:--"); return; }
    XAudioU64 seconds = ns / second;
    if (seconds >= 3600)
        snprintf(out, sizeof(out), "%llu:%02llu:%02llu", seconds / 3600, seconds / 60 % 60, seconds % 60);
    else snprintf(out, sizeof(out), "%llu:%02llu", seconds / 60, seconds % 60);
}

static void draw_slider(HDLE surface, Rect rect, int offset, bool enabled, bool active)
{
    int center = rect.y + rect.h / 2;
    fill(surface, {rect.x, center - 2, rect.w + 1, 4}, 0x454f5dff);
    if (enabled && offset) fill(surface, {rect.x, center - 2, offset, 4}, accent);
    fill(surface, {rect.x + offset - 4, center - 7, 9, 14}, active ? text : enabled ? accent : disabled);
}

static void draw_button(HDLE surface, Rect rect, Control control, const char *label, bool enabled)
{
    bool primary = control == Play && enabled;
    UINT32 color = !enabled ? panel : primary ? accent : 0x354251ff;
    if (pressed == control) color = primary ? 0xa0ddf2ff : 0x47586bff;
    fill(surface, rect, color);
    xtext_draw_ui_rect(surface, rect.x + 4, rect.y, rect.w - 8, rect.h, label, 12,
                       !enabled ? disabled : primary ? background : text, XTEXT_ALIGN_CENTER, 9);
}

static void redraw()
{
    INT64 token = xapi_BeginPaint(window, width, height);
    if (token <= 0) return;
    HDLE surface = static_cast<HDLE>(token);
    if (damage == All) fill(surface, {0, 0, width, height}, background);
    if (damage & Track)
    {
        fill(surface, {24, 22, 616, 94}, panel);
        fill(surface, {40, 38, 62, 62}, 0x2c4254ff);
        fill(surface, {74, 54, 4, 26}, accent);
        fill(surface, {74, 54, 12, 4}, accent);
        fill(surface, {62, 76, 16, 8}, accent);
        const char *name = player ? track_name : tr("audio_player.no_track", "未打开音频");
        xtext_draw_ui_rect(surface, 120, 38, 502, 36, name, 17, text);
        char format[64];
        if (player)
            snprintf(format, sizeof(format), "%u Hz · %s", playback.sample_rate,
                     playback.channels == 1 ? tr("audio_player.mono", "单声道") : tr("audio_player.stereo", "立体声"));
        else snprintf(format, sizeof(format), "%s", tr("audio_player.open_hint", "从文件管理器打开，或按 Ctrl+O"));
        xtext_draw_ui_rect(surface, 120, 74, 502, 24, format, 10, muted_text);
    }
    if (damage & Progress)
    {
        fill(surface, {24, 140, 616, 64}, background);
        bool enabled = can_seek();
        int offset = enabled ? slider_offset(display_position(), playback.duration_ns, progress_bar.w) : 0;
        draw_slider(surface, progress_bar, offset, enabled, pressed == Seek);
        char elapsed[24], duration[24];
        time_text(elapsed, display_position());
        time_text(duration, player ? playback.duration_ns : XAUDIO_DURATION_UNKNOWN);
        xtext_draw_ui_rect(surface, 28, 176, 230, 24, elapsed, 11, muted_text);
        xtext_draw_ui_rect(surface, 406, 176, 230, 24, duration, 11, muted_text, XTEXT_ALIGN_RIGHT);
    }
    if (damage & Transport)
    {
        draw_button(surface, open_button, Open, tr("audio_player.open", "打开"), true);
        draw_button(surface, play_button, Play, playing(playback.state) ? tr("audio_player.pause", "暂停") :
                    tr("audio_player.play", "播放"), can_play());
        draw_button(surface, stop_button, Stop, tr("audio_player.stop", "停止"),
                    can_play() && playback.state != XAUDIO_PLAYER_READY);
    }
    if (damage & Volume)
    {
        fill(surface, {364, 220, 276, 38}, background);
        xtext_draw_ui_rect(surface, 364, 220, 55, 38, tr("audio_player.volume", "音量"), 10, muted_text);
        draw_slider(surface, volume_bar, slider_offset(volume, XAUDIO_VOLUME_ONE, volume_bar.w),
                    true, pressed == SetVolume);
        char percent[8];
        snprintf(percent, sizeof(percent), "%u%%", (volume * 100 + XAUDIO_VOLUME_ONE / 2) / XAUDIO_VOLUME_ONE);
        xtext_draw_ui_rect(surface, 592, 220, 48, 38, percent, 10, text, XTEXT_ALIGN_RIGHT);
    }
    if (damage & Status)
    {
        fill(surface, {24, 278, 616, 24}, background);
        fill(surface, {24, 278, 616, 1}, 0x354251ff);
        xtext_draw_ui_rect(surface, 24, 283, 616, 24, status_text(), 10, notice_is_error ? 0xffa38dff : muted_text);
    }
    // Paint tracks damage in sheet coordinates, including the native frame.
    if (xapi_EndPaint(window, surface) == 0) damage = 0;
}

static void update_playback()
{
    if (!player) return;
    XAudioPlayerStatus next = {};
    next.size = sizeof(next);
    next.version = XAUDIO_ABI_VERSION;
    XAudioResult result = xapi_AudioPlayerQuery(player, &next);
    if (result < 0 || next.state == XAUDIO_PLAYER_ERROR)
    {
        if (result == 0) playback = next;
        playback.state = XAUDIO_PLAYER_ERROR;
        pressed = None;
        damage |= Progress | Transport | Volume;
        report(tr("audio_player.playback_error", "播放失败，请重新打开音频"), true);
        return;
    }
    if (next.state != playback.state) damage |= Transport | Status;
    bool position_changed = next.position_ns / second != playback.position_ns / second;
    if (can_seek())
        position_changed |= slider_offset(next.position_ns, next.duration_ns, progress_bar.w) !=
                            slider_offset(playback.position_ns, playback.duration_ns, progress_bar.w);
    if (next.duration_ns != playback.duration_ns || (pressed != Seek && position_changed)) damage |= Progress;
    playback = next;
}

static void show_open_error(XAudioResult result)
{
    switch (result)
    {
    case -EACCES:
    case -EPERM: report(tr("audio_player.denied", "没有读取此文件的权限"), true); break;
    case -ENOENT:
    case -ENOTDIR: report(tr("audio_player.missing", "找不到音频文件"), true); break;
    case -ENODEV: report(tr("audio_player.no_device", "没有可用的音频输出设备"), true); break;
    case -ENOEXEC:
    case -EISDIR:
    case -EINVAL:
    case -EOPNOTSUPP: report(tr("audio_player.unsupported", "音频损坏或格式不受支持"), true); break;
    default: report(tr("audio_player.open_error", "无法打开音频文件"), true); break;
    }
}

static void open_audio(const char *path)
{
    char absolute[path_capacity];
    int length;
    if (path[0] == '/') length = snprintf(absolute, sizeof(absolute), "%s", path);
    else
    {
        char directory[path_capacity];
        if (!getcwd(directory, sizeof(directory))) { show_open_error(-errno); return; }
        length = snprintf(absolute, sizeof(absolute), "%s%s%s", directory, !strcmp(directory, "/") ? "" : "/", path);
    }
    if (length < 0 || static_cast<size_t>(length) >= sizeof(absolute)) { show_open_error(-ENAMETOOLONG); return; }

    report(tr("audio_player.opening", "正在打开音频…"));
    redraw();
    XAudioPlayer next = 0;
    XAudioResult result = xapi_AudioPlayerOpen(absolute, &next);
    if (!result) result = xapi_AudioPlayerSetVolume(next, volume);
    if (result < 0 || __atomic_load_n(&closing, __ATOMIC_ACQUIRE))
    {
        if (next) xapi_AudioPlayerClose(next);
        if (result < 0) show_open_error(result);
        return;
    }
    if (player) xapi_AudioPlayerClose(player);
    player = next;
    applied_volume = volume;
    strcpy(current_path, absolute);
    strcpy(track_name, basename(absolute));
    for (char *p = track_name; *p; ++p)
        if (static_cast<unsigned char>(*p) < 0x20) *p = ' ';
    xapi_SetWindowTitle(window, track_name);
    playback = {};
    report(nullptr);
    if (xapi_AudioPlayerPlay(player) < 0) report(tr("audio_player.start_error", "无法开始播放"), true);
    update_playback();
    damage = All;
}

static void seek_to(XAudioU64 position)
{
    if (!can_seek()) return;
    report(tr("audio_player.seeking", "正在跳转…"));
    redraw();
    if (xapi_AudioPlayerSeek(player, position) < 0) report(tr("audio_player.seek_error", "无法跳转到所选位置"), true);
    else report(nullptr);
    update_playback();
    damage |= Progress;
}

static void activate(Control control)
{
    if (control == Open)
    {
        char path[path_capacity] = {};
        const char *start = current_path[0] ? current_path : getenv("HOME");
        if (!start || start[0] != '/') start = "/users";
        INT64 result = static_cast<INT64>(xapi_FileDialog(XAPI_FILE_DIALOG_OPEN,
            tr("audio_player.open_title", "打开音频文件"), const_cast<char *>(start), path, sizeof(path)));
        ctrl = false;
        if (result < 0) report(tr("audio_player.dialog_error", "无法打开文件选择窗口"), true);
        else if (path[0] && !__atomic_load_n(&closing, __ATOMIC_ACQUIRE)) open_audio(path);
        return;
    }
    if (!can_play()) return;
    XAudioResult result;
    if (control == Stop) result = xapi_AudioPlayerStop(player);
    else if (playing(playback.state)) result = xapi_AudioPlayerPause(player);
    else result = xapi_AudioPlayerPlay(player);
    update_playback();
    if (playback.state == XAUDIO_PLAYER_ERROR) return;
    // EOF may be delivered between the displayed state and a pause click.
    if (result >= 0 || (result == -EBUSY && playback.state == XAUDIO_PLAYER_COMPLETED)) report(nullptr);
    else report(tr("audio_player.control_error", "无法更新播放状态"), true);
}

static Control hit(int x, int y)
{
    if (open_button.contains(x, y)) return Open;
    if (volume_bar.contains_slider(x, y)) return SetVolume;
    if (can_play() && play_button.contains(x, y)) return Play;
    if (can_play() && playback.state != XAUDIO_PLAYER_READY && stop_button.contains(x, y)) return Stop;
    if (can_seek() && progress_bar.contains_slider(x, y)) return Seek;
    return None;
}

static void adjust_volume(int value)
{
    if (value < 0) value = 0;
    if (value > static_cast<int>(XAUDIO_VOLUME_ONE)) value = XAUDIO_VOLUME_ONE;
    volume = static_cast<UINT32>(value);
    damage |= Volume;
}

static void move_slider(int x)
{
    if (pressed == Seek)
    {
        seek_preview = slider_value(progress_bar, x, playback.duration_ns);
        damage |= Progress;
    }
    else if (pressed == SetVolume) adjust_volume(static_cast<int>(slider_value(volume_bar, x, XAUDIO_VOLUME_ONE)));
}

static void clear_press()
{
    if (pressed == Seek) damage |= Progress;
    else if (pressed == SetVolume) damage |= Volume;
    else if (pressed != None) damage |= Transport;
    pressed = None;
}

static void process(const Message &message)
{
    int x = static_cast<int>(message.high);
    int y = static_cast<int>(message.low);
    switch (message.type)
    {
    case MSG_POINTER_CANCEL: clear_press(); ctrl = false; break;
    case MSG_LBUTTON_PRESS:
        clear_press();
        pressed = hit(x, y);
        move_slider(x);
        if (pressed == Open || pressed == Play || pressed == Stop) damage |= Transport;
        break;
    case MSG_MOVE: move_slider(x); break;
    case MSG_LBUTTONUP:
    {
        Control control = pressed;
        move_slider(x);
        clear_press();
        if (control == Seek) seek_to(seek_preview);
        else if ((control == Open || control == Play || control == Stop) && control == hit(x, y)) activate(control);
        break;
    }
    case MSG_KEYUP: if (y == XKEY_CTRL) ctrl = false; break;
    case MSG_KEYDOWN:
        if (y == XKEY_CTRL) ctrl = true;
        else if ((ctrl && (y == 'o' || y == 'O')) || y == 15) activate(Open);
        else if (y == ' ' || y == XKEY_SPACE) activate(Play);
        else if (y == XKEY_ESC) clear_press();
        else if (y == XKEY_UP || y == XKEY_DOWN)
        {
            int step = XAUDIO_VOLUME_ONE / 20;
            adjust_volume(static_cast<int>(volume) + (y == XKEY_UP ? step : -step));
        }
        else if ((y == XKEY_LEFT || y == XKEY_RIGHT) && can_seek())
        {
            XAudioU64 position = playback.position_ns;
            if (position > playback.duration_ns) position = playback.duration_ns;
            if (y == XKEY_LEFT) position -= position < 5 * second ? position : 5 * second;
            else
            {
                XAudioU64 remaining = playback.duration_ns - position;
                position += remaining < 5 * second ? remaining : 5 * second;
            }
            seek_to(position);
        }
        break;
    }
}

static void receive(UINT64 type, UINT64 high, UINT64 low)
{
    if (type == MSG_CLOSE)
    {
        __atomic_store_n(&closing, true, __ATOMIC_RELEASE);
        return;
    }
    UINT64 timestamp;
    xapi_DecodePointerMessage(&type, &high, &low, &timestamp, nullptr);
    if (type != MSG_MOVE && type != MSG_LBUTTON_PRESS && type != MSG_LBUTTONUP && type != MSG_POINTER_CANCEL &&
        type != MSG_KEYDOWN && type != MSG_KEYUP) return;
    unsigned write = __atomic_load_n(&message_write, __ATOMIC_RELAXED);
    unsigned next = (write + 1) % (sizeof(messages) / sizeof(messages[0]));
    while (next == __atomic_load_n(&message_read, __ATOMIC_ACQUIRE))
    {
        if (type == MSG_MOVE || __atomic_load_n(&closing, __ATOMIC_ACQUIRE)) return;
        xapi_Sleep(1);
    }
    messages[write] = {type, high, low};
    __atomic_store_n(&message_write, next, __ATOMIC_RELEASE);
}

static void apply_volume()
{
    if (!player || volume == applied_volume) return;
    if (!can_play() || xapi_AudioPlayerSetVolume(player, volume) == 0) applied_volume = volume;
    else
    {
        volume = applied_volume;
        damage |= Volume;
        report(tr("audio_player.volume_error", "无法调整音量"), true);
    }
}
} // namespace

extern "C" int main(int argc, char **argv, char **)
{
    language = xapi_GetLanguage();
    XWINDOW description = {width, height, tr("audio_player.title", "音频播放器"), XWIN_NORMAL | XWIN_CLIENT_CLOSE_REQUEST};
    xapi_CreateWindow(&window, &description);
    if (!window) return 1;
    if (SetTimedMsgPrcor(window, receive) <= 0)
    {
        xapi_CloseWindow(window);
        return 1;
    }
    xapi_SetIcon(window, (char *)"/system/resources/icon/audio-player.png");
    if (argc > 1 && argv[1] && argv[1][0]) open_audio(argv[1]);
    else if (argc == 1 && argv[0] && argv[0][0] && strcasecmp(basename(argv[0]), "audio-player.elf") &&
             strcasecmp(basename(argv[0]), "audio-player")) open_audio(argv[0]);

    UINT64 last_poll = xapi_GetTimeNano();
    while (!__atomic_load_n(&closing, __ATOMIC_ACQUIRE))
    {
        // Process a bounded batch so a continuous drag cannot starve paints.
        unsigned read = __atomic_load_n(&message_read, __ATOMIC_RELAXED);
        unsigned end = __atomic_load_n(&message_write, __ATOMIC_ACQUIRE);
        while (read != end && !__atomic_load_n(&closing, __ATOMIC_ACQUIRE))
        {
            Message message = messages[read];
            read = (read + 1) % (sizeof(messages) / sizeof(messages[0]));
            __atomic_store_n(&message_read, read, __ATOMIC_RELEASE);
            process(message);
        }
        if (__atomic_load_n(&closing, __ATOMIC_ACQUIRE)) break;
        apply_volume();
        UINT64 now = xapi_GetTimeNano();
        if (can_play() && (playing(playback.state) || playback.duration_ns == XAUDIO_DURATION_UNKNOWN) &&
            now - last_poll >= poll_interval)
        {
            update_playback();
            last_poll = now;
        }
        if (damage) redraw();
        xapi_Sleep(8);
    }
    if (player) xapi_AudioPlayerClose(player);
    xapi_CloseWindow(window);
    return 0;
}
