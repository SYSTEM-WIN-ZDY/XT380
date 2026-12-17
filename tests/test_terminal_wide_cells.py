"""Execute BusyTerm's real cell painter and selection copier with wide cells."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, name):
    start = source.index("fn " + name + "(")
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class TerminalWideCellTests(unittest.TestCase):
    def test_wide_damage_selection_and_replacement(self):
        compiler = shutil.which("rustc")
        if not compiler:
            self.skipTest("A host Rust compiler is required")
        source = (ROOT / "user/busyterm.rs").read_text()
        harness = r'''
#![allow(dead_code, non_snake_case, static_mut_refs)]
use std::ffi::{c_char, c_void, CStr};
use std::sync::Mutex;
const VTERM_MAX_CHARS_PER_CELL: usize = 6;
const TERM_LEFT_X: i32 = 0;
const TERM_TOP_Y: i32 = 0;
const COLOR_FG: u32 = 0xffffff;
const COLOR_BG: u32 = 0;
const VTERM_COLOR_TYPE_MASK: u8 = 1;
const VTERM_COLOR_INDEXED: u8 = 1;
static mut G_VSCREEN: *mut () = 1 as *mut ();
static mut G_TERM_ROWS: i32 = 1;
static mut G_TERM_COLS: i32 = 4;
static mut G_WINDOW: u64 = 1;
static mut SELECT_ANCHOR: i32 = -1;
static mut SELECT_END: i32 = -1;
static mut G_CURSOR_VISIBLE: bool = false;
static mut G_CURSOR: VTermPos = VTermPos { row: 0, col: 0 };
static mut WIDE: bool = true;
static PIXELS: Mutex<[u32; 36]> = Mutex::new([0; 36]);
static BACKGROUNDS: Mutex<Vec<(i32, i32, u32)>> = Mutex::new(Vec::new());
static COPIED: Mutex<Vec<u8>> = Mutex::new(Vec::new());
#[derive(Clone, Copy)]
struct VTermPos { row: i32, col: i32 }
#[derive(Clone, Copy)]
struct Indexed { idx: u8 }
#[derive(Clone, Copy)]
struct VTermColor { indexed: Indexed }
struct VTermScreenCell {
    chars: [u32; VTERM_MAX_CHARS_PER_CELL], width: c_char,
    attrs: u32, fg: VTermColor, bg: VTermColor,
}
unsafe extern "C" { fn malloc(bytes: usize) -> *mut c_void; fn free(p: *mut c_void); }
fn cell_width() -> i32 { 9 }
fn cell_height() -> i32 { 20 }
fn vterm_screen_get_cell(_: *mut (), pos: VTermPos, cell: &mut VTermScreenCell) -> i32 {
    cell.chars = [0; 6]; cell.width = 1;
    match pos.col {
        0 if unsafe { WIDE } => { cell.chars[0] = '中' as u32; cell.width = 2; }
        1 if unsafe { WIDE } => cell.chars[0] = u32::MAX,
        0 => cell.chars[0] = 'A' as u32,
        1 => cell.chars[0] = 'B' as u32,
        _ => (),
    }
    1
}
fn vterm_color_to_xcolor(_: VTermColor, fallback: u32) -> u32 { fallback }
fn vterm_color_type(_: &VTermColor) -> u8 { 0 }
fn xterm_256_color(_: i32) -> u32 { 0 }
fn fill_rect(x: i32, _: i32, right: i32, _: i32, color: u32) {
    BACKGROUNDS.lock().unwrap().push((x, right, color));
    for p in &mut PIXELS.lock().unwrap()[x as usize..=right as usize] { *p = color; }
}
fn utf8_encode(codepoint: u32, out: &mut [u8; 5]) {
    *out = [0; 5];
    if let Some(ch) = char::from_u32(codepoint) {
        let mut bytes = [0; 4]; let text = ch.encode_utf8(&mut bytes);
        out[..text.len()].copy_from_slice(text.as_bytes());
    }
}
mod rust_text {
    pub fn draw_mono_line(_: u64, x: i32, _: i32, text: *const std::ffi::c_char, _: u32) {
        let wide = unsafe { *(text as *const u8) } >= 128;
        let right = (x + if wide { 18 } else { 9 }) as usize;
        for p in &mut super::PIXELS.lock().unwrap()[x as usize..right] { *p = 2; }
    }
}
fn xapi_ClipboardSetText(text: *const c_char, bytes: u64) {
    let copied = unsafe { std::slice::from_raw_parts(text as *const u8, bytes as usize) };
    *COPIED.lock().unwrap() = copied.to_vec();
}
''' + function(source, "draw_vterm_cell") + function(source, "copy_terminal_selection") + r'''
fn main() {
    draw_vterm_cell(0, 0);
    draw_vterm_cell(0, 1); // Damage starts at the continuation column.
    assert!(PIXELS.lock().unwrap()[..18].iter().all(|pixel| *pixel == 2));
    unsafe { SELECT_ANCHOR = 1; SELECT_END = 2; }
    draw_vterm_cell(0, 1);
    assert_eq!(*BACKGROUNDS.lock().unwrap().last().unwrap(), (0, 17, 0x285c85ff));
    copy_terminal_selection();
    assert_eq!(*COPIED.lock().unwrap(), "中".as_bytes());
    unsafe { SELECT_ANCHOR = 0; SELECT_END = 1; }
    copy_terminal_selection();
    assert_eq!(*COPIED.lock().unwrap(), "中".as_bytes());
    unsafe { WIDE = false; SELECT_ANCHOR = -1; }
    draw_vterm_cell(0, 0); draw_vterm_cell(0, 1);
    assert!(PIXELS.lock().unwrap()[..18].iter().all(|pixel| *pixel == 2));
    assert_eq!(*BACKGROUNDS.lock().unwrap().last().unwrap(), (9, 17, COLOR_BG));
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-wide-cells-") as directory:
            tmp = Path(directory)
            (tmp / "cells.rs").write_text(harness)
            binary = tmp / "cells"
            subprocess.run([compiler, "--edition=2024", "-A", "warnings", str(tmp / "cells.rs"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
