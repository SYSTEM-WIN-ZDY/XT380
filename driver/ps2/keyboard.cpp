#include <graphics/permissions.h>
#include <graphics/ime.h>
#include <input_method.h>
#include <xime.h>
#include <proto.hpp>
#include <atom_queue.h>
#include <dlinker.h>
#include <graphics/components/text_input_box.h>
#include <openxj380/config.h>
#include <openxj380/socket.h>
#include <serial_overlay.h>
#include <syscall/syscall.h>
#include <user/ctrlmenu.h>
#include <user/user.h>
#include <cpu/lock.h>
#include <ps2/receive_trace.h>
#include <ps2/status_probe.h>
extern mouse_dec ms_dec;

struct keyboard_buf kb_fifo;
static atom_queue kb_fifo_queue;
static volatile bool kb_fifo_ready = false;
static bool kb_replaying_boot;
static uint8_t kb_synth_buf[KB_BUF_SIZE];
static uint8_t *kb_synth_head = kb_synth_buf;
static uint8_t *kb_synth_tail = kb_synth_buf;
static volatile uint32_t kb_synth_lock = 0;
static bool kb_e0_prefix = false;
static bool kb_win_r_down = false;
static bool kb_win_d_down = false;
static bool kb_win_space_down = false;
static bool kb_win_shift_s_down = false;
static bool kb_alt_tab_down = false;
static bool kb_serial_overlay_l_down = false;
static bool kb_serial_overlay_l_consumed = false;
static uint8_t kb_win_keys_down = 0;
static bool kb_win_tap_pending = false;
static bool kb_control_center_requested = false;
static uint8_t kb_ps2_pressed_values[2][128];
static uint8_t kb_usb_pressed_values[256];
extern uint8_t keyboard_code[256];
extern uint8_t keyboard_code1[256];
static volatile uint64_t kb_layout = KEYBOARD_LAYOUT_US;
static volatile uint64_t kb_repeat_rate_hz = 40;
static volatile uint64_t kb_repeat_delay_ms = 500;
static volatile uint64_t kb_long_press_ms = 500;
extern "C" void keyboard_dispatch_key_message(uint64_t msg_type, uint8_t value, uint32_t evdev_key = 0);

#define KB_LONG_PRESS_SLOTS 32
struct keyboard_long_press_slot
{
    bool active;
    uint16_t key_id;
    uint8_t value;
    bool fired;
    uint64_t started_ns;
};

static keyboard_long_press_slot kb_long_press_slots[KB_LONG_PRESS_SLOTS];

static void keyboard_emit_openxj380_socket(void *regs_ptr, uint64_t error_code, uint8_t raw_scancode,
                                            uint8_t make_code, uint8_t value, bool extended, bool pressed)
{
    if (kb_replaying_boot) return;
#if !OPENXJ380_INPUT_OUTPUT_DISABLED
    OpenXJ380KeyboardInterruptInfo event = {};
    event.regs = regs_ptr;
    event.error_code = error_code;
    event.source = OPENXJ380_INPUT_SOURCE_PS2;
    event.raw_scancode = raw_scancode;
    event.make_code = make_code;
    event.value = value;
    event.message_type = (uint8_t)(pressed ? MSG_KEYDOWN : MSG_KEYUP);
    event.extended = extended ? 1 : 0;
    event.pressed = pressed ? 1 : 0;
    event.shift = kb_fifo.shift ? 1 : 0;
    event.ctrl = kb_fifo.ctrl ? 1 : 0;
    event.alt = kb_fifo.alt ? 1 : 0;
    event.win = kb_fifo.win ? 1 : 0;
    event.caps = kb_fifo.caps ? 1 : 0;
    OpenXJ380Socket_KeyboardInterrupt(&event);
#else
    (void)regs_ptr;
    (void)error_code;
    (void)raw_scancode;
    (void)make_code;
    (void)value;
    (void)extended;
    (void)pressed;
#endif
}

// USB HID keyboard usages are one byte wide, so keep one repeat slot per usage.
#define KB_USB_REPEAT_SLOTS 256
#define KB_PS2_TAB_MAKE_CODE 0x0f
#define KB_PS2_R_MAKE_CODE 0x13
#define KB_PS2_D_MAKE_CODE 0x20
#define KB_PS2_S_MAKE_CODE 0x1f
#define KB_PS2_L_MAKE_CODE 0x26
#define KB_PS2_SPACE_MAKE_CODE 0x39
#define KB_PS2_LEFT_WIN_MAKE_CODE 0x5b
#define KB_PS2_RIGHT_WIN_MAKE_CODE 0x5c
#define KB_USB_TAB_USAGE 0x2b
#define KB_USB_R_USAGE 0x15
#define KB_USB_D_USAGE 0x07
#define KB_USB_S_USAGE 0x16
#define KB_USB_L_USAGE 0x0f
#define KB_USB_SPACE_USAGE 0x2c
#define KB_USB_LEFT_GUI_USAGE 0xe3
#define KB_USB_RIGHT_GUI_USAGE 0xe7

enum keyboard_global_shortcut_key
{
    KeyboardGlobalShortcutNone,
    KeyboardGlobalShortcutTab,
    KeyboardGlobalShortcutRunDialog,
    KeyboardGlobalShortcutShowDesktop,
    KeyboardGlobalShortcutLauncher,
    KeyboardGlobalShortcutScreenshot,
    KeyboardGlobalShortcutSerialOverlay,
    KeyboardGlobalShortcutWin,
    KeyboardGlobalShortcutRightWin,
};

enum keyboard_global_shortcut_action
{
    KeyboardGlobalActionRunDialog,
    KeyboardGlobalActionShowDesktop,
    KeyboardGlobalActionLauncher,
    KeyboardGlobalActionScreenshot,
};

static constexpr unsigned kb_action_capacity = 32;
static spin_t kb_action_lock = SPIN_INIT;
static keyboard_global_shortcut_action kb_actions[kb_action_capacity];
static unsigned kb_action_head, kb_action_count;

static void keyboard_request_global_action(keyboard_global_shortcut_action action)
{
    // IRQ producers only publish a bounded value. In particular, an IRQ may
    // interrupt an application with restricted credentials or active VFS I/O.
    spin_lock(&kb_action_lock);
    if (kb_action_count < kb_action_capacity)
    {
        kb_actions[(kb_action_head + kb_action_count) % kb_action_capacity] = action;
        ++kb_action_count;
    }
    spin_unlock(&kb_action_lock);
}

static bool keyboard_take_global_action(keyboard_global_shortcut_action *action)
{
    spin_lock(&kb_action_lock);
    bool available = kb_action_count != 0;
    if (available)
    {
        *action = kb_actions[kb_action_head];
        kb_action_head = (kb_action_head + 1) % kb_action_capacity;
        --kb_action_count;
    }
    spin_unlock(&kb_action_lock);
    return available;
}

static void keyboard_run_global_action(keyboard_global_shortcut_action action);

struct keyboard_usb_repeat_slot
{
    bool active;
    uint8_t usage;
    uint8_t value;
    uint64_t next_repeat_ns;
};

static keyboard_usb_repeat_slot kb_usb_repeat[KB_USB_REPEAT_SLOTS];

static void kb_synth_lock_acquire()
{
    while (__sync_lock_test_and_set(&kb_synth_lock, 1) != 0)
    {
        while (kb_synth_lock != 0) { __asm__ volatile("pause"); }
    }
}

static void kb_synth_lock_release()
{
    __sync_lock_release(&kb_synth_lock);
}

static bool kb_value_repeatable(uint8_t value)
{
    return value == '\b' || value == '\n' || (value >= 32 && value < 127);
}

static uint8_t keyboard_dvorak_value(uint8_t make_code, bool shifted)
{
    char value = 0;
    switch (make_code)
    {
    case 0x0c: value = '['; break;
    case 0x0d: value = ']'; break;
    case 0x10: value = '\''; break;
    case 0x11: value = ','; break;
    case 0x12: value = '.'; break;
    case 0x13: value = 'p'; break;
    case 0x14: value = 'y'; break;
    case 0x15: value = 'f'; break;
    case 0x16: value = 'g'; break;
    case 0x17: value = 'c'; break;
    case 0x18: value = 'r'; break;
    case 0x19: value = 'l'; break;
    case 0x1a: value = '/'; break;
    case 0x1b: value = '='; break;
    case 0x1e: value = 'a'; break;
    case 0x1f: value = 'o'; break;
    case 0x20: value = 'e'; break;
    case 0x21: value = 'u'; break;
    case 0x22: value = 'i'; break;
    case 0x23: value = 'd'; break;
    case 0x24: value = 'h'; break;
    case 0x25: value = 't'; break;
    case 0x26: value = 'n'; break;
    case 0x27: value = 's'; break;
    case 0x28: value = '-'; break;
    case 0x2c: value = ';'; break;
    case 0x2d: value = 'q'; break;
    case 0x2e: value = 'j'; break;
    case 0x2f: value = 'k'; break;
    case 0x30: value = 'x'; break;
    case 0x31: value = 'b'; break;
    case 0x32: value = 'm'; break;
    case 0x33: value = 'w'; break;
    case 0x34: value = 'v'; break;
    case 0x35: value = 'z'; break;
    default:
        return shifted ? keyboard_code1[make_code] : keyboard_code[make_code];
    }

    if (!shifted) return (uint8_t)value;
    if (value >= 'a' && value <= 'z') return (uint8_t)(value - 'a' + 'A');
    switch (value)
    {
    case '\'': return '"';
    case ',': return '<';
    case '.': return '>';
    case '/': return '?';
    case '=': return '+';
    case '-': return '_';
    case '[': return '{';
    case ']': return '}';
    case ';': return ':';
    default: return (uint8_t)value;
    }
}

static uint8_t keyboard_dvorak_value_with_state(uint8_t make_code, bool shift, bool caps)
{
    uint8_t value = keyboard_dvorak_value(make_code, shift);
    if (value >= 'a' && value <= 'z' && (shift ^ caps))
        value = (uint8_t)(value - 'a' + 'A');
    else if (value >= 'A' && value <= 'Z' && !(shift ^ caps))
        value = (uint8_t)(value - 'A' + 'a');
    return value;
}

static uint8_t keyboard_usb_usage_to_make_code(uint8_t usage)
{
    static const uint8_t letter_make_codes[] = {
        0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x35,
    };
    if (usage >= 0x04 && usage <= 0x1d)
        return letter_make_codes[usage - 0x04];
    if (usage >= 0x1e && usage <= 0x27)
        return (uint8_t)(0x02 + usage - 0x1e);

    switch (usage)
    {
    case 0x28: return 0x1c;
    case 0x29: return 0x01;
    case 0x2a: return 0x0e;
    case 0x2b: return 0x0f;
    case 0x2c: return 0x39;
    case 0x2d: return 0x0c;
    case 0x2e: return 0x0d;
    case 0x2f: return 0x1a;
    case 0x30: return 0x1b;
    case 0x31: return 0x2b;
    case 0x33: return 0x27;
    case 0x34: return 0x28;
    case 0x35: return 0x29;
    case 0x36: return 0x33;
    case 0x37: return 0x34;
    case 0x38: return 0x35;
    default: return 0;
    }
}

static uint8_t keyboard_translate_usb_usage(uint8_t usage, bool shift, bool caps)
{
    if (__atomic_load_n(&kb_layout, __ATOMIC_RELAXED) != KEYBOARD_LAYOUT_DVORAK)
        return 0;

    uint8_t make_code = keyboard_usb_usage_to_make_code(usage);
    return make_code == 0 ? 0 : keyboard_dvorak_value_with_state(make_code, shift, caps);
}

// Publish physical keys alongside translated native values: Wayland clients
// use their own keymap and must also receive keys with no native character.
static uint32_t keyboard_usb_evdev_key(uint8_t usage)
{
    static const uint8_t letters[26] = {30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
                                        49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44};
    if (usage >= 0x04 && usage <= 0x1d) return letters[usage - 0x04];
    if (usage >= 0x1e && usage <= 0x27) return usage - 0x1e + 2;
    if (usage >= 0x3a && usage <= 0x43) return usage - 0x3a + 59;
    if (usage >= 0x68 && usage <= 0x73) return usage - 0x68 + 183;
    switch (usage)
    {
    case 0x28: return 28;
    case 0x29: return 1;
    case 0x2a: return 14;
    case 0x2b: return 15;
    case 0x2c: return 57;
    case 0x2d: return 12;
    case 0x2e: return 13;
    case 0x2f: return 26;
    case 0x30: return 27;
    case 0x31: return 43;
    case 0x33: return 39;
    case 0x34: return 40;
    case 0x35: return 41;
    case 0x36: return 51;
    case 0x37: return 52;
    case 0x38: return 53;
    case 0x39: return 58;
    case 0x44: return 87;
    case 0x45: return 88;
    case 0x49: return 110;
    case 0x4a: return 102;
    case 0x4b: return 104;
    case 0x4c: return 111;
    case 0x4d: return 107;
    case 0x4e: return 109;
    case 0x4f: return 106;
    case 0x50: return 105;
    case 0x51: return 108;
    case 0x52: return 103;
    case 0x58: return 96;
    case 0xe0: return 29;
    case 0xe1: return 42;
    case 0xe2: return 56;
    case 0xe3: return 125;
    case 0xe4: return 97;
    case 0xe5: return 54;
    case 0xe6: return 100;
    case 0xe7: return 126;
    default: return 0;
    }
}

static uint32_t keyboard_ps2_evdev_key(uint8_t make_code, bool extended)
{
    if (!extended) return make_code;
    switch (make_code)
    {
    case 0x1c: return 96;
    case 0x1d: return 97;
    case 0x35: return 98;
    case 0x38: return 100;
    case 0x47: return 102;
    case 0x48: return 103;
    case 0x49: return 104;
    case 0x4b: return 105;
    case 0x4d: return 106;
    case 0x4f: return 107;
    case 0x50: return 108;
    case 0x51: return 109;
    case 0x52: return 110;
    case 0x53: return 111;
    case 0x5b: return 125;
    case 0x5c: return 126;
    default: return 0;
    }
}

static void kb_synth_enqueue_locked(uint8_t value)
{
    if (value == 0 || graphics_permissions_active()) return;

    uint8_t *next = kb_synth_head + 1;
    if (next == kb_synth_buf + KB_BUF_SIZE) { next = kb_synth_buf; }

    if (next == kb_synth_tail) { return; }

    *kb_synth_head = value;
    kb_synth_head  = next;
}

static void keyboard_prepare_fifo()
{
    if (kb_fifo_ready) return;

    kb_fifo.p_head = kb_fifo.buf;
    kb_fifo.p_tail = kb_fifo.buf;
    kb_fifo.count  = 0;
    kb_fifo.ctrl   = false;
    kb_fifo.shift  = false;
    kb_fifo.alt    = false;
    kb_fifo.win    = false;
    kb_fifo.caps   = false;
    memset(kb_fifo.buf, 0, KB_BUF_SIZE);
    init_atom_queue(&kb_fifo_queue, kb_fifo.buf, KB_BUF_SIZE);
    kb_synth_head  = kb_synth_buf;
    kb_synth_tail  = kb_synth_buf;
    memset(kb_synth_buf, 0, sizeof(kb_synth_buf));
    memset(kb_ps2_pressed_values, 0, sizeof(kb_ps2_pressed_values));
    memset(kb_usb_pressed_values, 0, sizeof(kb_usb_pressed_values));
    memset(kb_usb_repeat, 0, sizeof(kb_usb_repeat));
    memset(kb_long_press_slots, 0, sizeof(kb_long_press_slots));
    kb_fifo_ready = true;
}

static void kb_synth_enqueue(uint8_t value)
{
    kb_synth_lock_acquire();
    kb_synth_enqueue_locked(value);
    kb_synth_lock_release();
}

static uint8_t kb_synth_dequeue()
{
    uint8_t value = 0;

    kb_synth_lock_acquire();
    if (kb_synth_tail != kb_synth_head)
    {
        value = *kb_synth_tail;
        kb_synth_tail++;
        if (kb_synth_tail == kb_synth_buf + KB_BUF_SIZE) {
            kb_synth_tail = kb_synth_buf;
        }
    }
    kb_synth_lock_release();
    return value;
}

static void keyboard_long_press_event(uint16_t key_id, uint8_t value, bool pressed)
{
    if (pressed)
    {
        if (value == 0 || graphics_permissions_active()) return;
        const uint64_t now = nanoTime();
        keyboard_long_press_slot *free_slot = NULL;
        for (size_t i = 0; i < KB_LONG_PRESS_SLOTS; ++i)
        {
            keyboard_long_press_slot *slot = &kb_long_press_slots[i];
            if (slot->active && slot->key_id == key_id) return;
            if (!slot->active && free_slot == NULL) free_slot = slot;
        }
        if (free_slot != NULL)
        {
            free_slot->active = true;
            free_slot->key_id = key_id;
            free_slot->value = value;
            free_slot->fired = false;
            free_slot->started_ns = now;
        }
        return;
    }

    for (size_t i = 0; i < KB_LONG_PRESS_SLOTS; ++i)
    {
        if (kb_long_press_slots[i].active && kb_long_press_slots[i].key_id == key_id)
        {
            kb_long_press_slots[i].active = false;
            return;
        }
    }
}

static void keyboard_long_press_service(uint64_t now)
{
    uint64_t threshold = __atomic_load_n(&kb_long_press_ms, __ATOMIC_RELAXED) * 1000000ULL;
    for (size_t i = 0; i < KB_LONG_PRESS_SLOTS; ++i)
    {
        keyboard_long_press_slot *slot = &kb_long_press_slots[i];
        if (!slot->active || slot->fired || now < slot->started_ns ||
            now - slot->started_ns < threshold)
            continue;
        slot->fired = true;
        keyboard_dispatch_key_message(MSG_KEYLONGPRESS, slot->value);
    }
}

static void kb_usb_repeat_service()
{
    uint64_t now = nanoTime();
    if (now == 0) return;

    keyboard_long_press_service(now);
    kb_synth_lock_acquire();
    for (size_t i = 0; i < KB_USB_REPEAT_SLOTS; ++i)
    {
        keyboard_usb_repeat_slot *slot = &kb_usb_repeat[i];
        if (!slot->active || now < slot->next_repeat_ns) { continue; }

        kb_synth_enqueue_locked(slot->value);
        keyboard_dispatch_key_message(MSG_KEYDOWN, slot->value);
        uint64_t rate = __atomic_load_n(&kb_repeat_rate_hz, __ATOMIC_RELAXED);
        if (rate == 0) rate = 1;
        slot->next_repeat_ns = now + 1000000000ULL / rate;
    }
    kb_synth_lock_release();
}

static uint8_t keyboard_translate_base_make_code(uint8_t make_code, bool shift,
                                                 bool caps)
{
    if (make_code >= 128) {
        return 0;
    }

    if (__atomic_load_n(&kb_layout, __ATOMIC_RELAXED) == KEYBOARD_LAYOUT_DVORAK)
    {
        return keyboard_dvorak_value_with_state(make_code, shift, caps);
    }

    uint8_t base = keyboard_code[make_code];
    if (base == 0) {
        return 0;
    }

    if (base >= 'a' && base <= 'z')
    {
        if (shift ^ caps) {
            return (uint8_t)(base - 'a' + 'A');
        }
        return base;
    }

    return shift ? keyboard_code1[make_code] : base;
}

uint8_t keyboard_translate_extended_make_code(uint8_t make_code)
{
    switch (make_code)
    {
    case 0x1c: return '\n';
    case 0x1d: return KEY_CTRL;
    case 0x35: return '/';
    case 0x38: return KEY_ALT;
    case 0x47: return KEY_HOME;
    case 0x48: return KEY_UP;
    case 0x49: return KEY_PAGE_UP;
    case 0x4b: return KEY_LEFT;
    case 0x4d: return KEY_RIGHT;
    case 0x4f: return KEY_END;
    case 0x50: return KEY_DOWN;
    case 0x51: return KEY_PAGE_DOWN;
    case 0x52: return KEY_INSERT;
    case 0x53: return KEY_DELETE;
    default: return 0;
    }
}

uint8_t keyboard_translate_event_value(uint8_t make_code, bool extended,
                                       bool shift, bool caps)
{
    if (extended) {
        return keyboard_translate_extended_make_code(make_code);
    }
    return keyboard_translate_base_make_code(make_code, shift, caps);
}

extern "C" void keyboard_dispatch_key_message(uint64_t type, uint8_t value, uint32_t evdev_key)
{
    if ((!value && !evdev_key) || graphics_permissions_active()) return;
    ImeRawKey event = {type, value, (uint64_t)ms_dec.sht_now,
        (uint32_t)((kb_fifo.shift ? XIME_MOD_SHIFT : 0) | (kb_fifo.ctrl ? XIME_MOD_CTRL : 0) |
                   (kb_fifo.alt ? XIME_MOD_ALT : 0) | (kb_fifo.win ? XIME_MOD_WIN : 0) |
                   (kb_fifo.caps ? XIME_MOD_CAPS : 0)), evdev_key};
    graphics_input_publish_key(event);
}

extern "C" void keyboard_service_global_shortcuts()
{
    // Process launch may allocate and wait for I/O; keep it out of keyboard IRQs.
    if (__atomic_exchange_n(&kb_control_center_requested, false, __ATOMIC_ACQ_REL) &&
        user_session_is_ready() && current_user != NULL && current_user->user_type != XUT_Root)
        xj380_launch_control_center(NULL, NULL);

    // The graphics worker owns execution and its kernel credentials. Pop before
    // doing any launch/window work, and bound each pass so input keeps flowing.
    keyboard_global_shortcut_action action;
    for (unsigned handled = 0; handled < kb_action_capacity && keyboard_take_global_action(&action); ++handled)
    {
        if (!graphics_permissions_active()) keyboard_run_global_action(action);
    }
}

static void keyboard_update_modifier_state(uint8_t make_code, bool extended,
                                           bool pressed)
{
    if (!extended)
    {
        switch (make_code)
        {
        case 0x2a:
        case 0x36:
            kb_fifo.shift = pressed;
            return;
        case 0x1d:
            kb_fifo.ctrl = pressed;
            return;
        case 0x38:
            kb_fifo.alt = pressed;
            if (!pressed)
            {
                kb_alt_tab_down = false;
                alt_tab_preview_commit(xwmii, sht_img);
            }
            return;
        case 0x3a:
            if (pressed) {
                kb_fifo.caps = kb_fifo.caps ^ 1;
            }
            return;
        default:
            return;
        }
    }

    switch (make_code)
    {
    case 0x1d:
        kb_fifo.ctrl = pressed;
        return;
    case 0x38:
        kb_fifo.alt = pressed;
        if (!pressed)
        {
            kb_alt_tab_down = false;
            alt_tab_preview_commit(xwmii, sht_img);
        }
        return;
    case KB_PS2_LEFT_WIN_MAKE_CODE:
    case KB_PS2_RIGHT_WIN_MAKE_CODE:
        kb_fifo.win = pressed;
        if (!pressed)
        {
            kb_win_r_down = false;
            kb_win_d_down = false;
            kb_win_space_down = false;
            kb_win_shift_s_down = false;
        }
        return;
    default:
        return;
    }
}

// Kernel-launched desktop utilities must keep the authenticated session on their process tree.
static void keyboard_launch_run_dialog()
{
    create_authenticated_session_process("/apps/system/elfrun/elfrun.elf");
}

static void keyboard_launch_launcher()
{
    if (focus_window_by_exe_path(xwmii, sht_img, "/apps/system/launcher/launcher.elf"))
    {
        return;
    }
    create_authenticated_session_singleton_process("/apps/system/launcher/launcher.elf");
}

static void keyboard_launch_snipping_tool()
{
    create_authenticated_session_singleton_process("/apps/system/snippingtool/snippingtool.elf");
}

static void keyboard_switch_window()
{
    alt_tab_preview_next(xwmii, sht_img);
}

static void keyboard_toggle_show_desktop()
{
    toggle_show_desktop(xwmii, sht_img);
}

static void keyboard_reset_win_shortcut_latches()
{
    kb_win_r_down = false;
    kb_win_d_down = false;
    kb_win_space_down = false;
    kb_win_shift_s_down = false;
}

static void keyboard_run_global_action(keyboard_global_shortcut_action action)
{
    switch (action)
    {
    case KeyboardGlobalActionRunDialog:
        keyboard_launch_run_dialog();
        return;
    case KeyboardGlobalActionShowDesktop:
        keyboard_toggle_show_desktop();
        return;
    case KeyboardGlobalActionLauncher:
        keyboard_launch_launcher();
        return;
    case KeyboardGlobalActionScreenshot:
        keyboard_launch_snipping_tool();
        return;
    default:
        return;
    }
}

static bool keyboard_handle_alt_tab_shortcut(bool pressed)
{
    if (pressed && kb_fifo.alt && !kb_alt_tab_down)
    {
        kb_alt_tab_down = true;
        keyboard_switch_window();
        return true;
    }

    if (!pressed) kb_alt_tab_down = false;
    return kb_fifo.alt;
}

static bool keyboard_handle_win_shortcut(bool pressed, bool *down_flag,
                                         keyboard_global_shortcut_action action)
{
    if (pressed && kb_fifo.win && !*down_flag)
    {
        *down_flag = true;
        keyboard_request_global_action(action);
        return true;
    }

    if (!pressed) *down_flag = false;
    return kb_fifo.win;
}

static bool keyboard_handle_screenshot_shortcut(bool pressed)
{
    if (pressed && kb_fifo.win && kb_fifo.shift && !kb_win_shift_s_down)
    {
        kb_win_shift_s_down = true;
        keyboard_request_global_action(KeyboardGlobalActionScreenshot);
        return true;
    }

    if (!pressed)
    {
        bool was_down = kb_win_shift_s_down;
        kb_win_shift_s_down = false;
        return was_down || (kb_fifo.win && kb_fifo.shift);
    }
    return kb_fifo.win && kb_fifo.shift;
}

static bool keyboard_handle_serial_overlay_shortcut(bool pressed)
{
    if (!pressed)
    {
        bool consumed = kb_serial_overlay_l_consumed;
        kb_serial_overlay_l_down = false;
        kb_serial_overlay_l_consumed = false;
        return consumed;
    }

    if (kb_serial_overlay_l_down) return kb_serial_overlay_l_consumed;
    kb_serial_overlay_l_down = true;
    // Track the physical press even without modifiers: typematic repeats must
    // not turn an already-held L into a new shortcut after Ctrl/Alt changes.
    if (!kb_fifo.ctrl || !kb_fifo.alt || kb_fifo.shift || kb_fifo.win) return false;
    kb_serial_overlay_l_consumed = serial_overlay_request_toggle();
    return kb_serial_overlay_l_consumed;
}

static bool keyboard_handle_global_shortcut_key(keyboard_global_shortcut_key key, bool pressed)
{
    if (graphics_permissions_active())
    {
        kb_fifo.shift = kb_fifo.ctrl = kb_fifo.alt = kb_fifo.win = false;
        kb_win_tap_pending = false;
        if (key == KeyboardGlobalShortcutSerialOverlay)
        {
            // A key held through a trusted dialog stays consumed until release.
            kb_serial_overlay_l_down = pressed;
            kb_serial_overlay_l_consumed = pressed;
        }
        return true;
    }
    if (key == KeyboardGlobalShortcutWin || key == KeyboardGlobalShortcutRightWin)
    {
        uint8_t mask = key == KeyboardGlobalShortcutWin ? 1 : 2;
        if (pressed)
        {
            if (kb_win_keys_down == 0)
                kb_win_tap_pending = !kb_fifo.shift && !kb_fifo.ctrl && !kb_fifo.alt;
            kb_win_keys_down |= mask;
        }
        else if ((kb_win_keys_down & mask) != 0)
        {
            kb_win_keys_down &= (uint8_t)~mask;
            if (kb_win_keys_down == 0)
            {
                // Wait for release so Win combinations never open the control center.
                if (kb_win_tap_pending)
                    __atomic_store_n(&kb_control_center_requested, true, __ATOMIC_RELEASE);
                kb_win_tap_pending = false;
                keyboard_reset_win_shortcut_latches();
            }
        }
        kb_fifo.win = kb_win_keys_down != 0;
        return true;
    }

    if (pressed && kb_win_keys_down != 0) kb_win_tap_pending = false;

    switch (key)
    {
    case KeyboardGlobalShortcutTab:
        return keyboard_handle_alt_tab_shortcut(pressed);
    case KeyboardGlobalShortcutRunDialog:
        return keyboard_handle_win_shortcut(pressed, &kb_win_r_down, KeyboardGlobalActionRunDialog);
    case KeyboardGlobalShortcutShowDesktop:
        return keyboard_handle_win_shortcut(pressed, &kb_win_d_down, KeyboardGlobalActionShowDesktop);
    case KeyboardGlobalShortcutLauncher:
        return keyboard_handle_win_shortcut(pressed, &kb_win_space_down, KeyboardGlobalActionLauncher);
    case KeyboardGlobalShortcutScreenshot:
        return keyboard_handle_screenshot_shortcut(pressed);
    case KeyboardGlobalShortcutSerialOverlay:
        return keyboard_handle_serial_overlay_shortcut(pressed);
    default:
        return false;
    }
}

static keyboard_global_shortcut_key keyboard_ps2_global_shortcut_key(uint8_t make_code, bool extended)
{
    if (extended)
    {
        switch (make_code)
        {
        case KB_PS2_LEFT_WIN_MAKE_CODE:
            return KeyboardGlobalShortcutWin;
        case KB_PS2_RIGHT_WIN_MAKE_CODE:
            return KeyboardGlobalShortcutRightWin;
        default:
            return KeyboardGlobalShortcutNone;
        }
    }

    switch (make_code)
    {
    case KB_PS2_TAB_MAKE_CODE:
        return KeyboardGlobalShortcutTab;
    case KB_PS2_R_MAKE_CODE:
        return KeyboardGlobalShortcutRunDialog;
    case KB_PS2_D_MAKE_CODE:
        return KeyboardGlobalShortcutShowDesktop;
    case KB_PS2_S_MAKE_CODE:
        return KeyboardGlobalShortcutScreenshot;
    case KB_PS2_L_MAKE_CODE:
        return KeyboardGlobalShortcutSerialOverlay;
    case KB_PS2_SPACE_MAKE_CODE:
        return KeyboardGlobalShortcutLauncher;
    default:
        return KeyboardGlobalShortcutNone;
    }
}

static keyboard_global_shortcut_key keyboard_usb_global_shortcut_key(uint8_t usage)
{
    switch (usage)
    {
    case KB_USB_TAB_USAGE:
        return KeyboardGlobalShortcutTab;
    case KB_USB_R_USAGE:
        return KeyboardGlobalShortcutRunDialog;
    case KB_USB_D_USAGE:
        return KeyboardGlobalShortcutShowDesktop;
    case KB_USB_S_USAGE:
        return KeyboardGlobalShortcutScreenshot;
    case KB_USB_L_USAGE:
        return KeyboardGlobalShortcutSerialOverlay;
    case KB_USB_SPACE_USAGE:
        return KeyboardGlobalShortcutLauncher;
    case KB_USB_LEFT_GUI_USAGE:
        return KeyboardGlobalShortcutWin;
    case KB_USB_RIGHT_GUI_USAGE:
        return KeyboardGlobalShortcutRightWin;
    default:
        return KeyboardGlobalShortcutNone;
    }
}

extern "C" void xj380_graphics_keyboard_event(const OpenXJ380KeyboardInterruptInfo *event)
{
    if (event == NULL) return;
    if (event->source == OPENXJ380_INPUT_SOURCE_PS2 && event->make_code == 0) return;

    keyboard_prepare_fifo();
    kb_fifo.shift = event->shift != 0;
    kb_fifo.ctrl  = event->ctrl != 0;
    kb_fifo.alt   = event->alt != 0;
    kb_fifo.win   = event->win != 0;
    kb_fifo.caps  = event->caps != 0;

    keyboard_global_shortcut_key shortcut = event->source == OPENXJ380_INPUT_SOURCE_USB
                                                ? keyboard_usb_global_shortcut_key(event->usb_usage)
                                                : keyboard_ps2_global_shortcut_key(event->make_code,
                                                                                   event->extended != 0);
    if (keyboard_handle_global_shortcut_key(shortcut, event->pressed != 0))
        return;

    keyboard_long_press_event((uint16_t)(event->make_code | (event->extended ? 0x100 : 0)),
                              event->value, event->pressed != 0);
    const uint32_t evdev_key = event->source == OPENXJ380_INPUT_SOURCE_USB
                                   ? keyboard_usb_evdev_key(event->usb_usage)
                                   : keyboard_ps2_evdev_key(event->make_code, event->extended != 0);
    keyboard_dispatch_key_message(event->message_type, event->value, evdev_key);
}

/*
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25， 26, 27, 28,
    29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41,
    42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54,
    55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68,
    69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88
*/

uint8_t keyboard_code[256] = {
    0, KEY_ESC, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
    KEY_TAB, 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
    KEY_CTRL, 'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
    KEY_SHIFT, '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', KEY_SHIFT,
    '*', KEY_ALT, ' ', KEY_CAPS, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10,
    KEY_NUML, KEY_SCROLL, '7', '8', '9', '-', '4', '5', '6', '+', '1', '2', '3', '0', '.', 0, 0, 0, KEY_F11, KEY_F12}; // +0x80 = 释放状态
uint8_t keyboard_code1[256] = {                                                                                          // 按下Shift
    0, KEY_ESC, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
    KEY_TAB, 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
    KEY_CTRL, 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '\"', '~',
    KEY_SHIFT, '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', KEY_SHIFT,
    '*', KEY_ALT, ' ', KEY_CAPS, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10,
    KEY_NUML, KEY_SCROLL, '7', '8', '9', '-', '4', '5', '6', '+', '1', '2', '3', '0', '.', 0, 0, 0, KEY_F11, KEY_F12};

// Boot-time AUX queries preserve already queued key bytes. Replay before
// normal IRQ delivery starts, through the unchanged keyboard decoder.
static uint8_t boot_keys[256];
static unsigned boot_key_count;
extern "C" bool keyboard_preserve_boot_byte(uint8_t value)
{
    if (boot_key_count == sizeof(boot_keys)) return false;
    boot_keys[boot_key_count++] = value;
    return true;
}

static void keyboard_process_ps2_byte(void *regs_ptr, uint64_t error_code, uint8_t x)
{
    if (x == 0xe0)
    {
        kb_e0_prefix = true;
        keyboard_emit_openxj380_socket(regs_ptr, error_code, x, 0, 0, true, true);
        return;
    }

    bool extended = kb_e0_prefix;
    bool pressed = (x & 0x80) == 0;
    bool key_release = !pressed;
    uint8_t make_code = pressed ? x : (uint8_t)(x & 0x7f);

    if (keyboard_handle_global_shortcut_key(keyboard_ps2_global_shortcut_key(make_code, extended), pressed))
    {
        keyboard_emit_openxj380_socket(regs_ptr, error_code, x, make_code, 0, extended, pressed);
        kb_e0_prefix = false;
        return;
    }

    uint8_t event_value = 0;
    if (make_code < 128)
    {
        uint8_t state_index = extended ? 1 : 0;
        if (pressed)
        {
            event_value = keyboard_translate_event_value(
                make_code,
                extended,
                kb_fifo.shift,
                kb_fifo.caps
            );
            kb_ps2_pressed_values[state_index][make_code] = event_value;
        }
        else
        {
            event_value = kb_ps2_pressed_values[state_index][make_code];
            if (event_value == 0)
            {
                event_value = keyboard_translate_event_value(
                    make_code,
                    extended,
                    kb_fifo.shift,
                    kb_fifo.caps
                );
            }
            kb_ps2_pressed_values[state_index][make_code] = 0;
        }
    }

    keyboard_update_modifier_state(make_code, extended, pressed);
    keyboard_dispatch_key_message(
        pressed ? MSG_KEYDOWN : MSG_KEYUP,
        event_value, keyboard_ps2_evdev_key(make_code, extended)
    );
    keyboard_long_press_event((uint16_t)(make_code | (extended ? 0x100 : 0)), event_value, pressed);

    keyboard_emit_openxj380_socket(regs_ptr, error_code, x, make_code, event_value, extended, pressed);

    kb_e0_prefix = false;

    if (key_release)
    {
        return;
    }

    uint8_t fifo_value = event_value;

    if (fifo_value == 0)
    {
        return;
    }

    if (!atom_push(&kb_fifo_queue, fifo_value))
    {
        atom_pop(&kb_fifo_queue);
        atom_push(&kb_fifo_queue, fifo_value);
    }

}

extern "C" void keyboard_replay_boot_bytes()
{
    // Boot owner calls once with IRQs/scheduling still disabled. No IRQ decoder
    // can race this replay, and no provider-hook echo can publish a second key.
    const auto count = boot_key_count;
    boot_key_count = 0;
    kb_replaying_boot = true;
    for (unsigned i = 0; i < count; ++i) keyboard_process_ps2_byte(NULL, 0, boot_keys[i]);
    kb_replaying_boot = false;
}

extern "C" void c_keyboard_handler(void *regs_ptr, uint64_t error_code)
{
    ps2_status_read_begin();
    keyboard_prepare_fifo();
    auto received = ps2_receive_begin(1, 0, 0, 0, false);
    received.status = inb(PS2_CMD_PORT);
    const uint8_t x = inb(0x60);
    ps2_status_read_end(1, received.cpu, received.sequence, received.begin_ns);
    received.byte = (received.status & 0x21U) == 0x21U ? x : 0;
    ps2_receive_end(received, 0, false, 0);
    keyboard_process_ps2_byte(regs_ptr, error_code, x);
    send_eoi();
}

uint8_t get_keyboard_input()
{
    keyboard_prepare_fifo();
    kb_usb_repeat_service();

    uint8_t synthetic = kb_synth_dequeue();
    if (synthetic != 0) {
        return synthetic;
    }

    int raw_input = atom_pop(&kb_fifo_queue);
    if (raw_input >= 0) { return (uint8_t)raw_input; }
    return NULL;
}

bool wait_ps2_write()
{
    for (size_t i = 0; i < MAX_WAIT_INDEX; ++i)
    {
        if (!(inb(PS2_CMD_PORT) & KB_STATUS_IBF)) return true;
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

bool wait_ps2_read()
{
    for (size_t i = 0; i < MAX_WAIT_INDEX; ++i)
    {
        if (!(inb(PS2_CMD_PORT) & KB_STATUS_OBF)) return true;
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

void keyboard_init()
{
    keyboard_prepare_fifo();
    if (!wait_ps2_write()) return;
    outb(PORT_KB_CMD, KBCMD_WRITE_CMD);
    if (!wait_ps2_read()) return;
    outb(PORT_KB_DATA, KB_INIT_MODE);
}

static bool keyboard_apply_ps2_typematic()
{
    uint64_t delay = __atomic_load_n(&kb_repeat_delay_ms, __ATOMIC_RELAXED);
    uint64_t rate = __atomic_load_n(&kb_repeat_rate_hz, __ATOMIC_RELAXED);
    if (rate < 2) rate = 2;
    if (rate > 30) rate = 30;

    uint8_t delay_code = delay <= 375 ? 0 : delay <= 625 ? 1 : delay <= 875 ? 2 : 3;
    uint64_t code = (30ULL * 8ULL + rate / 2) / rate;
    code = code > 8 ? code - 8 : 0;
    if (code > 31) code = 31;

    if (!wait_ps2_write()) return false;
    outb(PORT_KB_DATA, 0xf3);
    if (!wait_ps2_write()) return false;
    outb(PORT_KB_DATA, (uint8_t)((delay_code << 5) | code));
    return true;
}

extern "C" bool keyboard_set_settings(uint64_t layout, uint64_t repeat_rate_hz, uint64_t repeat_delay_ms,
                                       uint64_t long_press_ms)
{
    if (layout > KEYBOARD_LAYOUT_DVORAK) layout = KEYBOARD_LAYOUT_US;
    if (repeat_rate_hz < 1) repeat_rate_hz = 1;
    if (repeat_rate_hz > 100) repeat_rate_hz = 100;
    if (repeat_delay_ms > 5000) repeat_delay_ms = 5000;
    if (long_press_ms > 10000) long_press_ms = 10000;
    __atomic_store_n(&kb_layout, layout, __ATOMIC_RELAXED);
    __atomic_store_n(&kb_repeat_rate_hz, repeat_rate_hz, __ATOMIC_RELAXED);
    __atomic_store_n(&kb_repeat_delay_ms, repeat_delay_ms, __ATOMIC_RELAXED);
    __atomic_store_n(&kb_long_press_ms, long_press_ms, __ATOMIC_RELAXED);
    return keyboard_apply_ps2_typematic();
}

extern "C" uint64_t keyboard_get_layout()
{
    return __atomic_load_n(&kb_layout, __ATOMIC_RELAXED);
}

extern "C" uint64_t keyboard_get_repeat_rate_hz()
{
    return __atomic_load_n(&kb_repeat_rate_hz, __ATOMIC_RELAXED);
}

extern "C" uint64_t keyboard_get_repeat_delay_ms()
{
    return __atomic_load_n(&kb_repeat_delay_ms, __ATOMIC_RELAXED);
}

extern "C" uint64_t keyboard_get_long_press_ms()
{
    return __atomic_load_n(&kb_long_press_ms, __ATOMIC_RELAXED);
}

extern "C" void keyboard_push_input(uint8_t value)
{
    kb_synth_enqueue(value);
    keyboard_dispatch_key_message(MSG_KEYDOWN, value);
}

extern "C" void keyboard_usb_key_event(uint8_t usage, uint8_t value, uint8_t pressed)
{
    keyboard_prepare_fifo();
    const bool key_pressed = pressed != 0;
    const uint16_t key_id = (uint16_t)(0x200 | usage);
    if (!key_pressed)
    {
        // A permission dialog may consume the release. End the physical
        // hold before routing so repeat stops even when the app sees no key-up.
        kb_synth_lock_acquire();
        kb_usb_repeat[usage].active = false;
        kb_synth_lock_release();
        keyboard_long_press_event(key_id, 0, false);
    }
    keyboard_global_shortcut_key shortcut_key = keyboard_usb_global_shortcut_key(usage);

    if (shortcut_key == KeyboardGlobalShortcutWin || shortcut_key == KeyboardGlobalShortcutRightWin)
    {
        keyboard_handle_global_shortcut_key(shortcut_key, key_pressed);
        return;
    }

    // HID usages E0..E7 pair left/right modifiers four slots apart.
    // Native input sees one logical modifier, Wayland sees each physical edge.
    const bool other_side = usage >= 0xe0 && usage <= 0xe7 && value && kb_usb_pressed_values[usage ^ 4] == value;
    if (value == KEY_SHIFT)
    {
        kb_fifo.shift = key_pressed || other_side;
    }
    else if (value == KEY_CTRL)
    {
        kb_fifo.ctrl = key_pressed || other_side;
    }
    else if (value == KEY_ALT)
    {
        kb_fifo.alt = key_pressed || other_side;
        if (!kb_fifo.alt)
        {
            kb_alt_tab_down = false;
            alt_tab_preview_commit(xwmii, sht_img);
        }
    }
    else if (value == KEY_CAPS && key_pressed)
    {
        kb_fifo.caps = !kb_fifo.caps;
    }

    if (keyboard_handle_global_shortcut_key(shortcut_key, key_pressed))
    {
        if (!key_pressed)
        {
            kb_usb_pressed_values[usage] = 0;
        }
        return;
    }

    uint8_t event_value = value;
    if (!key_pressed && event_value == 0)
    {
        event_value = kb_usb_pressed_values[usage];
    }

    if (key_pressed)
    {
        uint8_t translated = keyboard_translate_usb_usage(usage, kb_fifo.shift, kb_fifo.caps);
        if (translated != 0) event_value = translated;
        kb_usb_pressed_values[usage] = event_value;
    }
    else
    {
        kb_usb_pressed_values[usage] = 0;
    }

    if (other_side) event_value = 0;
    keyboard_dispatch_key_message(key_pressed ? MSG_KEYDOWN : MSG_KEYUP, event_value, keyboard_usb_evdev_key(usage));
    if (!key_pressed)
    {
        // Keep legacy terminal input behavior consistent with the PS/2 path.
        if (event_value == KEY_CTRL) kb_synth_enqueue(0x9d);
        return;
    }
    keyboard_long_press_event(key_id, event_value, true);

    kb_synth_lock_acquire();
    keyboard_usb_repeat_slot *slot = &kb_usb_repeat[usage];
    kb_synth_enqueue_locked(event_value);
    slot->active = kb_value_repeatable(event_value);
    if (slot->active)
    {
        uint64_t now = nanoTime();
        slot->usage = usage;
        slot->value = event_value;
        uint64_t delay_ms = __atomic_load_n(&kb_repeat_delay_ms, __ATOMIC_RELAXED);
        slot->next_repeat_ns = now ? now + delay_ms * 1000000ULL : 0;
    }
    kb_synth_lock_release();
}

EXPORT_SYMBOL(keyboard_push_input);
EXPORT_SYMBOL(keyboard_usb_key_event);
