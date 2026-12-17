# Native text layout and reference calibration

Native UI text uses a font-specific reference box instead of a guessed vertical
padding. The UI reference is the union of the nonzero raster coverage of `H` and
`田`; the monospace reference is `H`. Missing reference glyphs are skipped, then
`H` or the font's vertical metrics provide a fallback. Calibration is specific
to the loaded font, size, size unit and reference policy. It never rescales an
individual glyph or moves characters within a run independently.

This aligns the selected reference across fonts. Lowercase letters, accents,
punctuation, Han glyphs and descenders retain the font designer's proportions;
they do not all have the same visible top or bottom.

## Coordinate contract

The shared `include/xtext.h` and `user/xapi/include/xtext.h` define
`XAPI_TEXT_LAYOUT` (7504), `XTextStyle`, `XTextMetrics` and `XTextRequest`.

| Property | Meaning |
| --- | --- |
| `XTEXT_SIZE_NATIVE` | Existing native size scale: font pixel height is `size * 2`. |
| `XTEXT_SIZE_EM_PIXELS` | Em size in pixels; used by CSS/litehtml. |
| `XTEXT_ANCHOR_REFERENCE` | `y` is the calibrated reference top. |
| `XTEXT_ANCHOR_BASELINE` | `y` is the typographic baseline. |
| `XTEXT_ANCHOR_LINE_TOP` | `y` is the font line box top, preserving legacy placement. |
| `advance_x` | Logical pen displacement, independent of bearing and ink width. |
| `reference_top`, `reference_bottom` | Signed, baseline-relative reference bounds; bottom is exclusive. |
| `ink_left/top/right/bottom` | Signed ink bounds relative to the selected anchor; right/bottom are exclusive. |
| `XTEXT_INK_LEFT` | Places the ink left edge at `x`; otherwise `x` is the logical pen origin. |
| `XTEXT_CLIP` | Clips raster output to the signed request rectangle and target surface. |
| Raw request `color` | `0xAARRGGBB`; public xapi wrappers convert their existing RGBA color argument. |

Measurement and rendering use the same face, scale, glyph advances and kerning.
Accumulate fractional advance before rounding the pen position. A glyph's ink
width, left bearing or clipping never changes the next glyph's pen position.
Font ascent, descent, line height, x-height and `0` advance are measured rather
than inferred from a label's text or the requested size.

Legacy `DrawText`, `DrawTextl`, `DrawSWText` and native `print_box_ttf*` entry
points remain available with their legacy line-top contract. New layout uses
explicit calibrated or baseline APIs. Fixed coordinate packing and whole-run
formatting are shared by the legacy adapters; application code does not add a
second calibration offset.

## Layout APIs

Kernel/module callers use `ttf_text_metrics` and `ttf_text_draw` for explicit
style, baseline and clipping. `text_draw_label` places the calibrated reference
top and the ink left edge. `text_draw_centered` centers the logical advance and
reference height within a rectangle. The helpers do not refresh the compositor;
existing paint transactions and damage queues retain that responsibility.

`include/graphics/text_layout.h` supplies a shared rectangle layout for native
controls. Its left-aligned variant keeps a logical pen origin, so text, prefix
measurement, caret positioning, hit testing and selection use the same x-axis.
Vertical centering computes:

```text
reference_height = reference_bottom - reference_top
baseline = rect_y + (rect_height - reference_height) / 2 - reference_top
```

User applications use `xapi_GetTextMetrics`, `xapi_GetTextPosition`, `xapi_DrawTextEx` or
`xapi_DrawTextBaseline` when they need explicit layout. `xapi_DrawTextTop` and
`xapi_DrawMonoTextTop` place a calibrated top. `xapi_DrawTextInRect` centers and
clips a label within a control rectangle. Coordinates are signed; clipping a
negative origin must not turn it into a large unsigned coordinate.

For browser CSS text, size is an em pixel size. litehtml receives measured font
ascent/descent, x-height and `0` advance. The painter converts the supplied font
top to the measured baseline, draws a complete text run, and applies the
requested clip rectangle. Per-character clipping and guessed `size + 4` metrics
must not return.

## Light, Bold and caller-owned font objects

The native font roles are `XTEXT_FONT_UI` (XJ380F.ttf), `XTEXT_FONT_MONO`
(XJ380C.ttf), `XTEXT_FONT_LIGHT` (XJ380L.ttf) and `XTEXT_FONT_BOLD` (XJ380B.ttf).
Light/Bold use the real bundled outlines. They support both size units, all
anchors, clipping, font/run metrics and UTF-8 caret positioning through the
existing `XTextStyle` APIs. Their automatic reference uses H plus 田, like UI;
mono retains its H reference and cell-preserving UI fallback.

`xapi_DrawTextLight`, `xapi_DrawTextBold` and `xapi_DrawTextSpecify` use the
legacy DrawText line-top anchor, ink-left x origin, native size (`size * 2`
pixel height) and RGBA color. Their lowercase `l` suffix variants return logical
advance through a `UINT32 *width`. New calls return zero on success and a
negative error on failure; width outputs are written only on success.
`xapi_CalcTextWidthLight`, `xapi_CalcTextWidthBold` and
`xapi_CalcTextWidthSpecify` return logical advance or a negative error.

`XTTF` is caller-owned, zero-initialized storage with a version, opaque handle,
font role and file size. Load fills it; uninstall releases its resource reference
and clears every field. The storage itself is never freed by XAPI:

```cpp
XTTF face = {};
if (xapi_LoadTextSpecify("XJ380B.ttf", &face) == 0)
{
    xapi_DrawTextSpecify(window, 20, 30, "Bold 中文", 12, 0x172435ff, &face);
    xapi_UninstallTextSpecify(&face);
}
```

For explicit layout, `xapi_DrawTextSpecifyEx` takes the loaded object, a style
and an optional clip rectangle. `xapi_GetTextMetricsSpecify` and
`xapi_GetTextPositionSpecify` use that same object; its face overrides the
style's `font` field. Copies of an XTTF alias one handle, so unloading one copy
invalidates the others. Reloading an already loaded object returns `-EBUSY`.
Uninstalling an all-zero object succeeds. Applications must synchronize
modifications of their XTTF storage; a draw already accepted by the kernel
retains its face even when another thread uninstalls the handle.

Names are exact cataloged filenames under `/system/resources/font/`: the four
names above. The loader checks file length and the pinned SHA-256 in
`font/ttf/font_catalog.h` before parsing newly read bytes. Unknown names and
paths return `-ENOENT`; changed bytes return `-EACCES`. The stb parser remains
restricted to trusted assets. Adding another resource requires reviewing its
source/license and updating the catalog, `FONTS.json`, staging and tests.
The manifest records the supplied files' hashes and embedded identity/license
metadata without claiming an independently verified upstream download identity.
Font notices and the applicable full license texts are installed under
`/system/licenses/fonts/` in ordinary and installer roots.

F/C retain their system-wide boot lifetime. L/B are initialized on demand;
requests through their builtin roles retain a system cache reference until
reboot. Loads through XTTF share backing bytes, with an independent reference
per successful load. When no handle, builtin cache or active operation retains
a face, its calibration entries and file pages are freed. Reloads get a new
generation, preventing stale metrics when an allocator reuses an address.
Handles belong to a process image: fork inherits independent references,
successful exec revokes the old image's handles, and quiescent process exit
reclaims handles, operation tickets and interrupted loads. These hooks do not
change the provider's documented concurrent-exec address-space limitation.
The bounded registry admits 1024 live/reserved handles system-wide and returns
`-ENFILE` on exhaustion, including a fork that cannot inherit all references.

The 96-byte version-1 request and all existing public signatures remain
compatible. Version 2 is a 104-byte request extending the version-1 prefix with
an opaque selected-font handle, plus load/unload operations. Header validation
copies the requested version's exact size and rechecks its header before use.
Both static XAPI objects and the product `libxapi.so.1` export the new functions.

Host ownership/ABI regressions: `python3 tests/test_font_api.py`,
`python3 tests/test_xtext_runtime.py`, `python3 tests/test_text_layout.py` and
`python3 tests/test_shared_xapi.py`. The disposable ext4 runtime regression is
`python3 tests/run_font_api_qemu.py --artifact-dir /tmp/font-api-evidence`;
it covers real L/B drawing, legacy pixels/clipping, fork/exec, tamper rejection,
normal password login, three ordinary application launches and control center.

## Native system surfaces

The following surfaces use calibrated layout:

- Window frame titles and their fog backing; Alt+Tab header, counter and item labels.
- Legacy desktop shortcut bar, clock, application messages and power menu.
- Dock window context menu and native application context menu rows.
- Normal and transactional native buttons, including their width measurement.
- Native input fields: a single baseline and logical advance for text, masked
  text, caret, selection, horizontal scrolling and UTF-8 hit testing.
- IME preedit, candidate rows, paging arrows, preview and mode capsule.
- Toast title/body/actions. Adjacent body lines use measured line height;
  notification height leaves room for both lines and action buttons. Stacking
  accumulates actual entry heights, including mixed action/no-action panels.
- Highlight notices. Coverage is cached with signed ink offsets; panel width
  and centering use logical advance, preserving overhangs and calibrated y.
- Legacy native power confirmation title, explanation, hint and centered buttons.
  This source is currently excluded by `OPENXJ380_XTUI_NO_GUI`; the active
  graphics module delegates power actions to the provider. It is not evidence
  that a live power confirmation dialog was exercised.

Font parsing, calibration and rendering stay outside sheet/dock spin locks.
Private paint surfaces remain valid raster targets before compositor publication.
Window lifetime pins, recoverable mutexes, generation validation and damage
publication follow the existing ownership rules.

## StardustUI integration

StardustUI is an external submodule with its own TrueType parser/rasterizer and
bitmap cache. Its XJ380 integration is deliberately updated separately; routing
all text through the native font API would discard custom font path/memory
support and change the framework's pixel-size contract.

The XJ380 renderer calibrates the same `H`/`田` reference in its own rasterizer.
Reference metrics are cached by font generation and pixel size. Measuring a
string returns logical advance and fixed reference height; changing a string
from lowercase to capitals or adding descenders no longer changes its baseline.
A bitmap keeps signed `origin_x`/`origin_y` offsets so accents and side bearings
can extend beyond the reference box without cropping. Cached and transient
platform blits apply those offsets. Font path changes, memory changes, clear,
and same-path reloads invalidate face/reference/platform cache generations.
The existing custom-font and C/F fallback policy is preserved. Other platform
rendering policies are unchanged.

Multiline TextBox rows query the separate full font line height rather than
the label reference height. XJ380 line height keeps the larger of hhea and
OS/2 typo spans, including their nonnegative line gaps; pixel conversion rounds
up. Existing ascent/descent and label calibration remain unchanged. The same
row step drives wrapping, scroll range, painting and the caret, leaving room
for accents/descenders before the next row paints its solid background.

Existing TextBox character-width/wrapping caches do not automatically follow a
runtime global font-family change on an already laid-out widget. Recreate the
affected TextBox when switching families. Validation loads each family before
widget layout; it does not claim this pre-existing live-switch limitation is fixed.

The parent repository's submodule gitlink alone does not contain these edits;
review and retain the accompanying StardustUI working-tree changes when
preparing the eventual submodule update.

## Validation and QEMU checklist

Host regressions:

```bash
python3 tests/test_text_input_box.py
python3 tests/test_paint_controls.py
python3 tests/test_highlight_notice.py
python3 tests/test_stardust_text.py
python3 tests/test_toast_layout.py
```

These cover UTF-8 editing/viewport/prefix advances and shared caret/selection
baseline, transactional control ownership and lock boundaries, highlight timing
and signed overhang caching, and the real StardustUI font pipeline. The
StardustUI regression compares split-run pixels, fixed reference heights,
accents/descenders/CJK, multiple sizes, font generation changes and adjacent
TextBox row coverage. Toast checks cover UTF-8 continuation, explicit newlines
and mixed-height stacking. Font tests use trusted bundled fonts plus an
installed DejaVu font when available.

For QEMU, build/stage the final binaries and boot with four virtual CPUs:

1. Compare the original F/C fonts, Xiaolai and DejaVu Sans/Mono in disposable
   image copies. Exercise native sizes 8, 10, 12, 16, 24 and 36 and CSS em sizes.
   Missing Han glyphs in DejaVu are a glyph-coverage condition.
2. Draw reference-top, baseline and line-top guides; inspect reference ink,
   measured ink, advance and clip boundaries for English, Chinese and mixed text.
   Include `H田`, `Hello`, `Agj`, accents, punctuation and strings with spaces.
3. Compare ordinary/deferred/transactional calls and legacy API adapters. Compare
   complete runs with split runs at measured pen advances, including nonzero x.
4. Exercise GUI login, desktop clock/dock, ordinary app launches and resizes,
   window titles, menus, buttons, input selection/caret and password fields.
5. Open IME candidates, mode capsule, toast actions, multiline Chinese/English
   notifications, highlight notices and the power confirmation dialog.
6. Inspect browser text, mixed Chinese/English lines, form controls, selection,
   scrolled/clipped regions and multiple CSS font sizes. Open StardustUI Hello,
   Layout and DuckChat examples, including custom font changes if exposed.
7. Compare screenshots with declared coordinates, record serial failures, and
   exit QEMU normally. Keep evidence outside the source tree. Delete temporary
   font copies, probes and image copies; restore the selected production fonts.

A successful host test or build does not replace these screen checks. Record
which QEMU surfaces/fonts/sizes were actually observed when reporting results.
