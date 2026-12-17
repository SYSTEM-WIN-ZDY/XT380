//! Native text layout ABI shared by the Rust GUI applications.
#![allow(dead_code)]

use core::ffi::c_char;

#[repr(C)]
pub struct TextStyle {
    pub font: u32,
    pub size: u32,
    pub unit: u32,
    pub anchor: u32,
    pub reference: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Default)]
pub struct TextMetrics {
    pub size: u32,
    pub version: u32,
    pub ascent: i32,
    pub descent: i32,
    pub line_gap: i32,
    pub line_height: i32,
    pub reference_top: i32,
    pub reference_bottom: i32,
    pub x_height: i32,
    pub ch_width: i32,
    pub advance_x: i32,
    pub ink_left: i32,
    pub ink_top: i32,
    pub ink_right: i32,
    pub ink_bottom: i32,
    pub glyphs: u32,
}

#[repr(C)]
struct TextRect { x: i32, y: i32, width: i32, height: i32 }

unsafe extern "C" {
    fn xapi_GetTextMetrics(style: *const TextStyle, text: *const c_char, metrics: *mut TextMetrics) -> i64;
    fn xapi_DrawTextEx(handle: u64, x: i32, y: i32, text: *const c_char, style: *const TextStyle,
                       color: u32, clip: *const TextRect) -> i64;
    fn xapi_DrawTextInRect(handle: u64, x: i32, y: i32, width: i32, height: i32,
                           text: *mut c_char, size: u32, color: u32);
}

pub fn metrics(font: u32, size: u32, text: *const c_char) -> TextMetrics {
    let style = TextStyle { font, size, unit: 0, anchor: 0, reference: 0, reserved: 0 };
    let mut metrics = TextMetrics::default();
    if unsafe { xapi_GetTextMetrics(&style, text, &mut metrics) } < 0 {
        metrics.ascent = size as i32 * 3 / 2;
        metrics.descent = size as i32 / 2;
        metrics.line_height = metrics.ascent + metrics.descent;
        metrics.reference_top = -metrics.ascent;
        metrics.ch_width = size as i32;
    }
    metrics
}

pub fn reference_y(top: i32, height: i32, size: u32) -> i32 {
    let metrics = metrics(0, size, core::ptr::null());
    top + (height - (metrics.reference_bottom - metrics.reference_top)) / 2
}

pub fn draw_in_rect(handle: u64, x: i32, top: i32, width: i32, height: i32,
                    text: *mut c_char, size: u32, color: u32) {
    unsafe { xapi_DrawTextInRect(handle, x, top, width, height, text, size, color); }
}

#[derive(Clone, Copy)]
pub struct MonoCell { pub width: i32, pub height: i32, pub baseline: i32 }

static mut MONO_CELL: MonoCell = MonoCell { width: 9, height: 20, baseline: 15 };

pub fn init_mono_cell() {
    let metrics = metrics(1, 10, core::ptr::null());
    let height = metrics.line_height.max(metrics.ascent + metrics.descent).max(1);
    unsafe {
        MONO_CELL = MonoCell {
            width: metrics.ch_width.max(1), height,
            baseline: metrics.ascent + (height - metrics.ascent - metrics.descent) / 2,
        };
    }
}

pub fn mono_cell() -> MonoCell { unsafe { MONO_CELL } }

pub fn draw_mono_line(handle: u64, x: i32, top: i32, text: *const c_char, color: u32) {
    let style = TextStyle { font: 1, size: 10, unit: 0, anchor: 1, reference: 0, reserved: 0 };
    unsafe {
        xapi_DrawTextEx(handle, x, top + mono_cell().baseline, text, &style, color, core::ptr::null());
    }
}
