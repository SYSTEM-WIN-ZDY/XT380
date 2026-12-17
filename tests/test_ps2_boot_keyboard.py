"""Execute real byte decode/replay and product hook recursion boundaries."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from test_graphics_mouse_input import function_source

ROOT = Path(__file__).resolve().parents[1]
PREFIX = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>
struct OpenXJ380KeyboardInterruptInfo
{
    void *regs; uint64_t error_code; uint8_t source, route, raw_scancode, make_code, value, message_type;
    uint8_t extended, pressed, shift, ctrl, alt, win, caps, usb_usage;
};
enum { OPENXJ380_INPUT_SOURCE_PS2, OPENXJ380_INPUT_ROUTE_XJ380_PS2_IRQ = 1,
       OPENXJ380_INPUT_ROUTE_XJ380_USB, MSG_KEYDOWN = 10, MSG_KEYUP };
#define OPENXJ380_INPUT_OUTPUT_DISABLED 0
struct { bool shift{}, ctrl{}, alt{}, win{}, caps{}; } kb_fifo;
static std::vector<uint8_t> kb_fifo_queue;
static uint8_t kb_ps2_pressed_values[2][128];
static bool kb_e0_prefix, kb_replaying_boot, graphics_forwarding_xj380_keyboard_irq;
static uint8_t boot_keys[256], next_byte;
static unsigned boot_key_count, echoes, eois, reads, begin_reads, end_reads;
struct Key { unsigned type; uint8_t value; uint32_t evdev; };
static std::vector<Key> keys;
static void keyboard_prepare_fifo() {}
static bool keyboard_handle_global_shortcut_key(int, bool) { return false; }
static int keyboard_ps2_global_shortcut_key(uint8_t, bool) { return 0; }
static uint8_t keyboard_translate_event_value(uint8_t code, bool extended, bool shift, bool)
{ return !extended && code == 0x1e ? (shift ? 'A' : 'a') : 0; }
static void keyboard_update_modifier_state(uint8_t code, bool, bool down)
{ if (code == 0x2a) kb_fifo.shift = down; }
static void keyboard_dispatch_key_message(uint64_t type, uint8_t value, uint32_t evdev = 0)
{ if (value || evdev) keys.push_back({unsigned(type), value, evdev}); }
static void keyboard_long_press_event(uint16_t, uint8_t, bool) {}
static bool atom_push(std::vector<uint8_t> *queue, uint8_t value) { queue->push_back(value); return true; }
static uint8_t atom_pop(std::vector<uint8_t> *queue)
{ assert(!queue->empty()); auto value = queue->back(); queue->pop_back(); return value; }
static void OpenXJ380Socket_KeyboardInterrupt(OpenXJ380KeyboardInterruptInfo *);
struct Received { uint32_t cpu = 0; uint64_t sequence = 1, begin_ns = 1; uint8_t status, byte; };
static Received ps2_receive_begin(unsigned irq, int, int, int, bool) { assert(irq == 1); return {}; }
static void ps2_receive_end(Received, int, bool, int) {}
static void ps2_status_read_begin() { ++begin_reads; }
static void ps2_status_read_end(unsigned irq, unsigned, uint64_t, uint64_t) { assert(irq == 1); ++end_reads; }
static const int PS2_CMD_PORT = 0x64;
static uint8_t inb(unsigned port) { ++reads; return port == 0x64 ? 1 : next_byte; }
static void send_eoi() { ++eois; }
static void keyboard_usb_key_event(uint8_t, uint8_t, uint8_t) { assert(false); }
static void xj380_graphics_keyboard_event(const OpenXJ380KeyboardInterruptInfo *event)
{ ++echoes; keyboard_dispatch_key_message(event->message_type, event->value); }
'''
SUFFIX = r'''
static void OpenXJ380Socket_KeyboardInterrupt(OpenXJ380KeyboardInterruptInfo *event)
{ graphics_keyboard_event(event); }
static void irq(uint8_t value)
{
    next_byte = value;
    OpenXJ380KeyboardInterruptInfo event{};
    event.route = OPENXJ380_INPUT_ROUTE_XJ380_PS2_IRQ;
    assert(graphics_keyboard_event(&event));
}
int main()
{
    // Replay is outside the IRQ hook's recursion guard. The production replay
    // guard must avoid a second GUI event through the provider hook.
    for (uint8_t byte : {0x2a, 0x1e, 0x9e, 0xaa, 0xe0, 0x1d, 0xe0, 0x9d})
        assert(keyboard_preserve_boot_byte(byte));
    keyboard_replay_boot_bytes();
    assert(keys.size() == 6 && keys[1].value == 'A' && keys[2].value == 'A');
    for (unsigned i = 0; i < 6; ++i)
    {
        const unsigned physical[] = {42, 30, 30, 42, 97, 97};
        const unsigned edges[] = {MSG_KEYDOWN, MSG_KEYDOWN, MSG_KEYUP, MSG_KEYUP, MSG_KEYDOWN, MSG_KEYUP};
        assert(keys[i].evdev == physical[i] && keys[i].type == edges[i]);
    }
    assert(keyboard_ps2_evdev_key(0x0f, false) == 15); // Tab
    assert(keyboard_usb_evdev_key(0x2b) == 15 && keyboard_usb_evdev_key(0xe4) == 97);
    assert(keyboard_usb_evdev_key(0x01) == 0); // HID rollover is not a physical key.

    assert(!kb_fifo.shift && !kb_e0_prefix && !boot_key_count && !kb_replaying_boot);
    assert(kb_fifo_queue == std::vector<uint8_t>{'A'} && !echoes && !reads && !eois);
    keyboard_replay_boot_bytes(); assert(keys.size() == 6);
    // Normal IRQ routing still performs one status/data read and one EOI,
    // with matching make/up events, even though emission calls back into it.
    irq(0x1e); irq(0x9e);
    assert(keys.size() == 8 && keys[6].value == 'a' && keys[7].value == 'a');
    assert(kb_fifo_queue == (std::vector<uint8_t>{'A', 'a'}));
    assert(eois == 2 && reads == 4 && begin_reads == 2 && end_reads == 2 && !echoes);
    for (unsigned i = 0; i < sizeof(boot_keys); ++i) assert(keyboard_preserve_boot_byte(0));
    assert(!keyboard_preserve_boot_byte(0) && boot_key_count == sizeof(boot_keys));
}
'''


class BootKeyboardTests(unittest.TestCase):
    def test_preserved_keys_publish_once_and_irq_decode_retains_read_eoi_policy(self):
        keyboard = (ROOT / 'driver/ps2/keyboard.cpp').read_text()
        graphics = (ROOT / 'kmod/graphics/graphics.cpp').read_text()
        signatures = ['static uint32_t keyboard_usb_evdev_key(', 'static uint32_t keyboard_ps2_evdev_key(',
                      'static void keyboard_emit_openxj380_socket(',
                      'extern "C" bool keyboard_preserve_boot_byte(',
                      'static void keyboard_process_ps2_byte(', 'extern "C" void keyboard_replay_boot_bytes(',
                      'extern "C" void c_keyboard_handler(']
        actual = '\n'.join(function_source(keyboard, signature) for signature in signatures)
        actual += '\n' + function_source(graphics, 'static bool graphics_keyboard_event(')
        with tempfile.TemporaryDirectory(prefix='xj380-boot-keys-') as temporary:
            work = Path(temporary)
            cpp, binary = work / 'test.cpp', work / 'test'
            cpp.write_text(PREFIX + actual + SUFFIX)
            subprocess.run(['g++', '-std=c++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                            str(cpp), '-o', str(binary)], check=True, timeout=60)
            subprocess.run([binary], check=True, timeout=20,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
