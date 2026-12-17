#include <errno.h>
#include <x3api.h>
#include <xtext_layout.h>
#include <xj380_i18n.h>

static HDLE window;
static bool running = true, redraw = true, confirm_clear;
static XImeU32 options = XIME_DATA_ENABLED | XIME_DATA_PUNCTUATION;
static int language;
static char status[160];
static UINT64 actions[32];
static unsigned action_read, action_write;

static char *tr(const char *key)
{
    return (char *)xapi_Translate(language, key, NULL);
}

static XImeUserData request(unsigned operation)
{
    XImeUserData value = {};
    value.size = sizeof(value);
    value.version = XIME_ABI_V2;
    value.operation = operation;
    strcpy(value.id, "xingji.pinyin");
    return value;
}

static bool preferences(XImeUserData *value)
{
    *value = request(XIME_DATA_INFO);
    INT64 result = xapi_ImeUserData(value);
    if (result < 0)
    {
        snprintf(status, sizeof(status), "%s (%lld)",
                 tr("pinyin_settings.unable_to_load_pinyin_settings"), result);
        return false;
    }
    options = value->flags & XIME_DATA_OPTIONS;
    return true;
}

static void toggle(unsigned flag)
{
    XImeUserData value;
    if (!preferences(&value)) return;
    value.operation = XIME_DATA_SET_OPTIONS;
    value.flags = options ^ flag;
    INT64 result = xapi_ImeUserData(&value);
    if (result == 0)
    {
        options = value.flags & XIME_DATA_OPTIONS;
        snprintf(status, sizeof(status), "%s", tr("pinyin_settings.saved_changes_take_effect_immediately"));
    }
    else
        snprintf(status, sizeof(status), "%s (%lld)", tr("pinyin_settings.save_failed_refresh_and_retry"), result);
}

static void clear_learning()
{
    if (!confirm_clear)
    {
        confirm_clear = true;
        snprintf(status, sizeof(status), "%s", tr("pinyin_settings.click_clear_again_to_erase_learned_words_options_stay"));
        return;
    }
    XImeUserData value;
    if (preferences(&value))
    {
        value.operation = XIME_DATA_CLEAR;
        INT64 result = xapi_ImeUserData(&value);
        if (result == 0) snprintf(status, sizeof(status), "%s", tr("pinyin_settings.learned_words_have_been_cleared"));
        else snprintf(status, sizeof(status), "%s (%lld)", tr("pinyin_settings.unable_to_clear_learned_words"), result);
    }
    confirm_clear = false;
}

static void switch_language()
{
    XImeState state = {};
    state.size = sizeof(state); state.version = XIME_ABI_VERSION;
    if (xapi_ImeGetState(&state) < 0 || strcmp(state.active, "xingji.pinyin"))
    {
        snprintf(status, sizeof(status), "%s", tr("pinyin_settings.select_xingji_pinyin_in_control_center_first"));
        return;
    }
    XImeMode mode = {};
    mode.size = sizeof(mode); mode.version = XIME_ABI_VERSION;
    mode.mode = state.mode == XIME_MODE_CHINESE ? XIME_MODE_ENGLISH : XIME_MODE_CHINESE;
    INT64 result = xapi_ImeSetMode(&mode);
    if (result == 0) snprintf(status, sizeof(status), "%s", tr("pinyin_settings.language_switched_you_can_also_tap_shift"));
    else snprintf(status, sizeof(status), "%s (%lld)", tr("pinyin_settings.unable_to_switch_input_language"), result);
}

static void row(int y, const char *title, const char *description, unsigned id, unsigned flag)
{
    xtext_draw_ui_rect(window, 24, y, 480, 20, title, 11, 0x172a3aff, XTEXT_ALIGN_LEFT, 9);
    xtext_draw_ui_wrapped_rect(window, 24, y + 20, 480, 38, description, 10, 0x667583ff, 8);
    xapi_DeleteButton(window, id);
    xapi_Button(window, id, 520, y + 5, options & flag ? tr("pinyin_settings.on") : tr("pinyin_settings.off"));
}

static void draw()
{
    xapi_DrawRect(window, 0, 0, 639, 419, 0xf7f9fcff, true);
    xapi_DrawRect(window, 0, 0, 639, 71, 0x2474c6ff, true);
    xtext_draw_ui_rect(window, 24, 8, 592, 34, tr("pinyin_settings.xingji_pinyin_settings"),
                       18, 0xffffffff, XTEXT_ALIGN_LEFT, 14);
    xtext_draw_ui_rect(window, 24, 44, 592, 24, tr("pinyin_settings.input_preferences_for_the_current_account"),
                       11, 0xffffffff, XTEXT_ALIGN_LEFT, 9);
    row(92, tr("pinyin_settings.next_word_suggestions"),
        tr("pinyin_settings.off_by_default_suggest_the_next_word_after_a_commit"),
        1001, XIME_DATA_PREDICTION);
    row(154, tr("pinyin_settings.personal_learning"),
        tr("pinyin_settings.adapt_ranking_to_your_choices_off_keeps_learned_words"), 1002, XIME_DATA_ENABLED);
    row(216, tr("pinyin_settings.chinese_punctuation"),
        tr("pinyin_settings.use_chinese_punctuation_in_chinese_mode"), 1003, XIME_DATA_PUNCTUATION);
    const unsigned ids[] = {1004, 1005, 1006, 1007};
    for (unsigned id : ids) xapi_DeleteButton(window, id);
    xapi_ButtonEmp(window, 1004, 24, 284,
                   confirm_clear ? tr("pinyin_settings.confirm_clear") : tr("pinyin_settings.clear_learned_words"));
    XImeState state = {};
    state.size = sizeof(state); state.version = XIME_ABI_VERSION;
    char *mode_label = tr("pinyin_settings.switch_chinese_english");
    if (xapi_ImeGetState(&state) == 0 && !strcmp(state.active, "xingji.pinyin"))
        mode_label = state.mode == XIME_MODE_CHINESE ? tr("pinyin_settings.chinese_english") :
                                                     tr("pinyin_settings.english_chinese");
    xapi_ButtonEmp(window, 1005, 210, 284, mode_label);
    xapi_ButtonEmp(window, 1006, 450, 284, tr("pinyin_settings.refresh"));
    xapi_Button(window, 1007, 538, 368, tr("pinyin_settings.close"));
    xtext_draw_ui_wrapped_rect(window, 24, 320, 592, 42,
                               tr("pinyin_settings.tap_shift_to_switch_languages_caps_lock_types_directly"),
                               10, 0x667583ff, 8);
    xtext_draw_ui_wrapped_rect(window, 24, 366, 496, 46, status, 10, 0x172a3aff, 8);
    xapi_RefreshWindow(window);
}

static void action(UINT64 high)
{
    if (high != 1004) confirm_clear = false;
    if (high == 1001) toggle(XIME_DATA_PREDICTION);
    else if (high == 1002) toggle(XIME_DATA_ENABLED);
    else if (high == 1003) toggle(XIME_DATA_PUNCTUATION);
    else if (high == 1004) clear_learning();
    else if (high == 1005) switch_language();
    else if (high == 1006)
    {
        XImeUserData value;
        if (preferences(&value)) snprintf(status, sizeof(status), "%s", tr("pinyin_settings.refreshed"));
    }
    else if (high == 1007) { running = false; xapi_CloseWindow(window); return; }
    redraw = true;
}

static void message(UINT64 type, UINT64 high, UINT64)
{
    if (type != MSG_CRL) return;
    // Window callbacks run on a message thread. Apply preferences and render
    // on the main thread so status/options cannot change halfway through draw.
    unsigned write = __atomic_load_n(&action_write, __ATOMIC_RELAXED);
    unsigned next = (write + 1) % 32;
    while (next == __atomic_load_n(&action_read, __ATOMIC_ACQUIRE)) xapi_Sleep(1);
    actions[write] = high;
    __atomic_store_n(&action_write, next, __ATOMIC_RELEASE);
}

int main()
{
    language = xj380_read_language();
    // Enumeration initializes/provisions the registry even before a text field
    // has focused. Settings cannot register their own executable as an engine.
    XImeList list = {};
    list.size = sizeof(list); list.version = XIME_ABI_VERSION;
    xapi_ImeEnum(&list);
    XImeUserData value;
    if (preferences(&value)) snprintf(status, sizeof(status), "%s", tr("pinyin_settings.ready"));
    XWINDOW definition = {};
    definition.title = tr("pinyin_settings.xingji_pinyin_settings");
    definition.width = 640; definition.height = 420; definition.sets = XWIN_NORMAL;
    xapi_CreateWindow(&window, &definition);
    SetMsgPrcor(window, message);
    while (running)
    {
        unsigned read = __atomic_load_n(&action_read, __ATOMIC_RELAXED);
        while (running && read != __atomic_load_n(&action_write, __ATOMIC_ACQUIRE))
        {
            UINT64 id = actions[read];
            read = (read + 1) % 32;
            __atomic_store_n(&action_read, read, __ATOMIC_RELEASE);
            action(id);
        }
        if (!running) break;
        if (redraw) { redraw = false; draw(); }
        xapi_Sleep(16);
    }
    return 0;
}
