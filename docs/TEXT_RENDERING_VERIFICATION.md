# Text positioning verification

The subsequent application rectangle audit is recorded in
[`TEXT_LAYOUT_AUDIT.md`](TEXT_LAYOUT_AUDIT.md). It corrects residual caller-side
offsets found by reviewing real QEMU application pages after the initial font
migration; the initial application captures below are not the final layout audit.

The text change adds a versioned measurement/drawing syscall, reference-character calibration for native UI labels, and measured CSS font metrics for the browser. Existing native size units remain supported; browser CSS sizes use em pixels.

## Focused automated checks

Run on 2026-11-02:

| Check | Result | Coverage |
| --- | --- | --- |
| `python3 -m unittest discover -s tests -p test_xtext_runtime.py` | PASS | Real freestanding XAPI wrappers: signed coordinates, font/run metrics, baseline/reference anchors, exact caret operation, explicit clip, RGBA-to-ARGB conversion, rectangle centering and invalid arguments. |
| `python3 -m unittest discover -s tests -p test_browser_app.py` | PASS, ASan/UBSan | Production browser with hosted litehtml/QuickJS: measured 8/16/31px metrics, mixed Latin/CJK, kerning advance, negative-x whole-run clipping, plus existing navigation/forms regression checks. |
| `python3 -m unittest discover -s tests -p test_browser_fixed.py` | PASS, ASan/UBSan | Production fixed-position drawing and native interaction regression with the new measured text bridge. |
| `python3 -m unittest discover -s tests -p test_xtext_float.py` | PASS, ASan/UBSan | Production `%f`/`%F` versus host `snprintf`: finite range/subnormal/nonfinite/-0, rounding, precision, padding, truncation, randomized values, varargs and distinct native CSS font cache keys. |
| Freestanding Clang syntax check of `user/xapi/xtext.cpp` | PASS | Runtime headers and ABI declarations compile with the target's freestanding include configuration. |

## Native browser visual probe

`python3 tests/run_browser_text_qemu.py --skip-build --artifact-dir <evidence-directory>` builds a test executable from the production browser source and boots it in a disposable copy of `XJ380.img`. It updates only that copy with the current kernel, modules and temporary login probe. The disk and temporary executable are removed when the runner exits.

The probe renders local HTML at CSS 8, 16, 24 and 36px with UI and monospace faces, Latin, Chinese, accents and descenders. It records measured baselines and ink bounds, checks baseline movement after a 96px scroll, and reads back a negative-x clipped UTF-8 run to verify that no ink escapes the clip. It also checks an actual URL caret and a CSS 24px form field: full-run caret queries, native IME coordinates and caret pixels must agree. Evidence consists of initial/scrolled/clipped/caret screenshots, serial and QEMU logs, source/binary hashes and `result.json`.

The first native run found a real font-cache collision: floating-point font sizes produced identical keys because the XAPI formatter did not implement `%f`. The production formatter now supports fixed decimal binary64 conversion, with differential host coverage.

The final native browser run passed **53 checks with zero failures**. All eight UI/monospace rows use the requested CSS sizes; sixteen visible label draws have real pixels inside their measured ink bounds. Shared rows move by exactly 96px when scrolled. The negative-x run produced 2507 ink pixels and zero pixels outside the clip; its visible client bounds were `(30, 76)` to `(270, 117)`. The URL caret and IME both used client x=171; the CSS 24px field caret and IME both used x=47, with visible caret pixels at the measured columns.

Evidence is in `/tmp/xj380-text-implementation/browser-qemu-final/`: `result.json`, `serial.log`, `qemu.log`, and the initial, scrolled, clipped and caret PNG screenshots. The capture waits for the first desktop composition to settle. The runner removes its disposable image and build directory automatically.

The default monospace face does not contain the accented Latin samples É/é and À/à; those show the face's missing-glyph symbol. The UI face renders them. This is a font-coverage limitation, independent of the measured baseline/clip checks.

The formatter uses a fixed 1100-byte decimal buffer. Binary64 conversion needs fewer than 800 significant decimal digits and at most 1074 exponent iterations. Large requested precision streams trailing zeros through the bounded writer; it does not allocate a precision-sized buffer.

## Native engine and controls

The production engine passed `tests/test_text_layout.py` with ASan/UBSan over
192 real-font configurations: bundled F/C, Xiaolai and installed DejaVu Sans;
UI/mono roles; native/em units; sizes 8, 9, 10, 11, 12, 14, 16, 20, 24, 32,
36 and 40. Checks compare reference/baseline/line-top coverage, negative-origin
clipping against a full-run crop, multiline spacing, trailing-space advances,
long UTF-8 fractional/kerning advances and exact caret positions at UTF-8
boundaries. These are raster/layout checks, rather than only API mock tests.

`tests/run_text_qemu.py --skip-build` passed in four-CPU QEMU/TCG with the
original F/C faces, DejaVu Sans/Mono and Xiaolai. The final three-font matrix
produced 270 screenshot position samples and 15 PNGs in
`/tmp/xj380-text-fixed-qemu-tnttkj7b` (plus JSON and serial evidence):

- Six sizes (8/10/12/16/24/36), UI and mono, English and Chinese coverage.
- Native reference-top drawing in both login/fullscreen and framed windows;
  em-pixel drawing in the login surface. Normal client origin is applied once.
- Signed negative-x clip equals a crop of the same full UTF-8 run.
- Legacy DrawText/DrawTextl pixel equality at nonzero x and logical width return.
- Legacy DrawSWText pixel equality with explicit mono line-top placement.
- Transactional buttons/input/password fields, selection, exact AV caret pixel,
  private paint publication, and rejection of a caret inside a UTF-8 sequence.

A final original-font run in `/tmp/xj380-text-fixed-qemu-appvzck_` additionally
checks visibility of a legacy white-label button on a contrasting background.
Its bridge now publishes damage consistently with the ordinary button API.
The later toast stacking fix does not alter font rasterization or coordinates.

The raster uses coverage greater than zero for reference calibration. Screenshot
analysis accounts for antialiased text blended over the colored guide line;
thresholding only dark or gray pixels would incorrectly report a one-row shift.
The independent sample columns are clipped to prevent wide 36px glyph runs from
contaminating the next sample's bounds.

DejaVu has no Han coverage, so its missing-glyph boxes are not counted as Chinese
alignment evidence. The original mono font also lacks the accented Latin samples
used by the browser fixture. Calibration preserves a font's letter proportions;
it does not force arbitrary accents, lowercase letters and descenders to have
identical visible bounds.

Additional production component regressions passed:
`test_text_input_box.py`, `test_paint_controls.py`, `test_window_paint.py`,
`test_highlight_notice.py`, `test_toast_layout.py`, `test_stardust_text.py` and
`test_app_text_layout.py`. They cover exact kerned caret/hit positions, private
paint lifetime/locking, signed highlight coverage, multilingual notification
line spacing and mixed-height stacks, and 144 independent StardustUI reference
samples with custom-font reload invalidation.

All font substitutions and executable/image staging were confined to disposable
copies. The runners remove their temporary image, font copies and probe binaries;
logs, JSON and screenshots remain outside the repository. The normal production
font resources were not replaced. The legacy power-confirmation implementation
is currently excluded by its build macro and is not claimed as a live QEMU check.

## Application and system UI checks

The first-party C++ and Rust applications now use explicit reference-top drawing
for labels. Control labels use their enclosing rows/rectangles; Login and XML
Viewer carets use the exact text-position API and the same visible-left origin
as drawing. Shell, BusyTerm and Texter use measured monospace cells and a shared
baseline for text, caret, selection, scrolling and hit coordinates. The default
face reported a 9px cell width, 20px line height, 15px ascent and 5px descent in
the guest. No first-party application outside the compatibility runtime retains
an old `DrawText`, `DrawTextl` or `DrawSWText` call.

Four-CPU QEMU/TCG application evidence is retained under
`/tmp/xj380-text-implementation/apps-qemu/`. These checks use the normal bundled
font resources; the separate native matrix above covers substituted fonts.

| Flow | Observed result | Main screenshots |
| --- | --- | --- |
| Production Login | 40-unit heading, user/password labels, password ink/caret and successful authentication. | `login-initial.png`, `login-password.png`, `desktop.png` |
| Production OOBE | 36-unit heading, 16/14-unit text, three input rows, 13-unit centered action label, password caret and successful first-account creation. | `oobe-initial.png`, `oobe-filled.png`, `oobe-desktop.png` |
| Desktop and Dock | Icon labels and 10-unit topbar labels are visible; topbar text is centered in its 24px band. | `desktop.png` |
| Production Run dialog | Prompt, path field/caret and native action buttons fit their containers. | `run-dialog.png`, `run-english.png` |
| Production Launcher | 15-unit search text and mixed-language 11/10-unit result rows fit and align. | `launcher-calc.png`, `launcher-texter.png` |
| Production File Manager | Path/header, centered sidebar labels and file-name/type rows align with their containers. | `fmanager-final.png` |
| Production Texter | Mixed Chinese/English document, gutter numbers and caret share the measured cell grid; command labels fit their buttons. | `texter-final.png` |
| Production Calc | The internal title is separated from the display; 24-unit display text and 20-unit button labels fit. | `matrix-calc.png` |
| Production BusyTerm | Twenty-four PTY lines scroll; mixed CJK/English and ANSI color remain aligned, the full Chinese glyphs survive repaint, wide-to-ASCII replacement clears old ink, and the cursor stays on the 20px grid. | `accepted-terminal-complete.png` |
| Production StardustUI | HelloWorld label, button and multiline TextBox render with the full typographic row height; the layout example also launches. | `proof-hello-production.png`, `matrix-layout.png` |
| StardustUI content fixtures | The production TextBox implementation shows three adjacent rows containing `ÁÉÅ`, `Hgjpq` and Chinese at sizes 16 and 24, without row overlap or erasure. Only the example's initial text/size changes in temporary copies. | `proof-hello16.png`, `proof-hello24.png` |
| System IME | A real native field receives Shift mode switching, `nihao` preedit, nine candidates, preview and Space commit to `你好`. Mode bubble and all three candidate-panel rows fit below the caret. | `proof-ime-mode.png`, `proof-ime-candidate.png`, `proof-ime-commit.png` |
| Notifications and Highlight | Two action cards and one shorter actionless card stack without overlap. Mixed-language titles, two body lines and action labels fit. The Highlight banner is centered. Notification IDs are 1/2/3; Highlight returns 0. | `proof-notices.png` |

Login/OOBE and the initial application checks used the production login program
and real desktop shortcuts. Later checks used a temporary guest driver to launch
unchanged applications with inherited fixture credentials. BusyTerm received its
test output through the actual `/dev/pts/1` slave. The clone received the existing
`resources/apps/busybox` binary because the starting image lacked Bash/BusyBox;
no new dependency was linked into an application or kernel.

The terminal run exposed a separate wide-cell repaint defect: libvterm marks a
Chinese glyph's second column with `UINT32_MAX`; treating it as an ordinary cell
painted over the glyph's right half. BusyTerm now redraws the leading cell when
that continuation is damaged. Selecting either half paints/copies the whole
glyph. `tests/test_terminal_wide_cells.py` executes the production Rust painter
and selection copier for continuation-only damage, either-half selection and
wide-to-ASCII replacement. This test, `test_app_text_layout.py`, the twelve Login
lifecycle scenarios, clipboard routing, input-method and permission-client
regressions passed. The final complete integration build also passed.

To expose the entire notification stack, the last diagnostic guest kernel links
a temporary `--wrap=serial_overlay_init` no-op. This disables only initialization
of the development serial overlay in that cloned kernel; production
`out/kernel.krl`, font rendering and graphics modules are unchanged by the wrap.
Original-kernel Login/OOBE/application captures remain available separately.

One manual multiwindow run stalled while creating another Run dialog, and a
later manual Run dialog stopped accepting keys. Those observations are retained
in the guest logs; they are not classified as glyph-position defects. The guest
driver subsequently launched all required applications, and the final native
field accepted keyboard input, IME candidates and commit. No application launch
limit, rate limit or scheduler workaround was introduced. These are selected
production flows and shared-renderer checks, not a claim that every menu in
every application was manually exercised.

The disposable image, temporary account, sample files, copied BusyBox, guest
driver, overlay wrapper and content-fixture sources/binaries are removed after
capture. PNGs, JSON coverage metadata and logs are retained outside the tree;
the original disk image and normal font resources are not modified.

## Commit scope

The baseline font commit contains the font ABI/engine, application migration,
StardustUI integration and font-specific browser changes. Browser module/DOM,
rich-button, fixed-position and TLS changes remain separate. Browser harness
results above were recorded on the combined working tree; those parallel test
files are retained for the separate browser commit. The baseline is followed by
a further per-surface QEMU layout audit for remaining manual coordinate padding.
## Native Light/Bold and XTTF verification — 2026-11-16

The native font API extension passed the complete `./ninja -f build.ninja all -j6`
build. The following host checks passed (40 unittest methods in total):

- `test_font_api.py`: ASan/UBSan ownership, in-flight unload, process isolation,
  fork/exec/exit cleanup, failed output rollback, concurrent loading, handle-table
  exhaustion, exact version-1 request size and trusted catalog hashes.
- `test_xtext_runtime.py`: production freestanding wrappers and both ABI header copies.
- `test_text_layout.py`: 576 real-font configurations, including supplied L/B files.
- `test_image_layout.py`: ordinary and installer roots include all four fonts and notices.
- `test_shared_xapi.py`: 10 tests, including real PIC runtime and text symbol exports.
- Native text input, paint controls, highlight, toast, application text layout,
  graphics syscall scope and StardustUI regressions: 22 tests.

`tests/run_font_api_qemu.py` passed all three disposable ext4 cases with four TCG
CPUs and 2 GiB RAM. The font probe compared builtin/selected pixels and metrics,
checked legacy clipping and controls, inherited a font across fork, revoked it
on exec, cleared caller-owned XTTF objects and rejected stale handles. A separate
boot changed one Bold font byte and verified `-EACCES`. Both probes wrote
run-specific `DONE_PASS 0` records to the guest filesystem; serial logs alone
are incomplete because the bounded serial transport can drop diagnostics.

The ordinary GUI case completed password login, approved the stock file-manager
access request through its normal dialog, opened three independent file-manager
windows, and displayed the control center. All QEMU instances exited with code 0.
Kernel, graphics-module, shared-XAPI and new-font hashes in the report match the
final workspace artifacts. Evidence is under
`/tmp/xj380-font-api-qemu-20261116-final/` (`result.json`, per-case logs/screenshots
and probe `proof.txt` files). The existing `XJ380.img` was not modified.
