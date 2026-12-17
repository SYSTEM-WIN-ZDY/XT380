# Application text rectangle audit

This follow-up audits application layout after the calibrated font implementation
in commit `74984471` (StardustUI commit `6ff506f`). Calibration removes the font's
origin offset, but existing callers can still contain coordinates that compensated
for the former offset. The screenshots and measurements below cover those callers.
The earlier renderer/API verification remains in `TEXT_RENDERING_VERIFICATION.md`.

The audit boots the production applications in four-CPU QEMU/TCG. Temporary drawing
wrappers record the requested client coordinates, font, size, reference height,
advance, ink bounds and clip, then forward to the production renderer. Screenshots
are reviewed against the actual control rectangles and the per-line records.
Mouse and keyboard actions exercise the real application message handlers.

All staging uses disposable copies of `XJ380.img`. Locale is set for both the audit
account and the effective Root identity used by inherited processes. The quiet
diagnostic kernel disables only the development serial overlay in the copied
image. Production fonts, accounts, permissions and disk contents are unchanged.

## Layout rules

- A label is positioned within its actual layout rectangle using the calibrated
  reference height. A terminal/document line uses the font's full line height.
- Measured ink bounds determine horizontal label placement; logical advances
  determine caret positions and adjacent text runs.
- Labels retain their original rectangle as their clip, including after center
  or right alignment. Explicitly permitted fitting reduces font size when the
  reference box or actual ink overhang cannot fit.
- Localized labels determine field/column widths. Multiline descriptions wrap
  at measured UTF-8 scalar boundaries and use full font line spacing.
- Painting and hit testing share row origins and control bounds. Correcting a
  label must not leave its clickable region at the old position.

## Application observations

| Surface | Observed problem and correction | Real QEMU coverage |
| --- | --- | --- |
| File Manager | Path, category/header, list and icon labels had separate old offsets. The path uses its actual input rectangle; column headers share the sidebar header band; list painting and hit testing share one row origin. | Chinese/English lists, selection, native context menu, inline rename and an actual empty subdirectory. Three fonts also cover accented/CJK filenames and path fitting. |
| Login and first-account setup | English labels could extend into their input fields. Labels, fields, caret and action text now follow shared rectangles; invisible account-list hit regions no longer intercept the upper half of the login arrow. The account-creation button includes the measured label width and padding. | Password editing, errors, authentication and first-account setup, in both languages; extra DejaVu Login and Xiaolai setup captures. |
| Control Center | The large title was high in its header; Return to desktop was at the top of its button. Long status text crossed into the next column. Titles/buttons now use their real rectangles; columns reserve their neighbors' width; long descriptions wrap. | Home, application list and settings pages in both languages. |
| Task Manager | Header title/summary were 4px above button labels. Long thread names painted into the state column; chart titles touched the 100 tick; English Performance exceeded its 80px tab. | Task table and performance charts in both languages, including a click in the newly widened part of the English tab. |
| Calendar | Today's date was about 12px above its button row; month, weekdays and footer used unrelated offsets. | Chinese/English month view, previous/next month and Today. |
| Clock | Tab labels missed their hit rectangles, edit time was 13px left of center, and button/footer/subtitle offsets differed. | Two saved alarms, repeat labels, stopwatch, Start and Lap, in both languages. |
| About XJ380 | English System Type touched its value; the product name had insufficient right padding. The value column follows measured labels with a 16px gap; the English product title fits at native size 21. | Chinese/English complete About window. |
| Desktop icon labels | A long folder name was centered beyond the left screen edge and could extend into the neighboring icon cell. Labels now use measured UTF-8-safe ellipsis and ink centering inside their 110px cell, with the same local clip for foreground and shadow. | Bare desktop with short system labels and long first-/second-column labels, original/DejaVu/Xiaolai fonts. |
| Network configuration | Help rows were 16px apart with a 20px font line, causing a 2px ink overlap. Rows now use the full font line height. Input and status use their actual bands. | Complete Chinese/English help, header, input and status. |
| File picker | The input beginning at x84 erased the English File name label. Its x now follows the measured label (x119 in the observed English case); label/value/footer share their row geometry. | Open and Save, Chinese/English, including a prefilled filename. |
| XML Viewer | Header/status and button labels used fixed offsets. Their actual rows/rectangles now determine placement. | Header, controls, status and 20px baseline body rows in both languages. |
| Installer | Buttons used a fixed left inset and omitted the rectangle's last pixel in vertical centering. | Real session-unavailable page and its English switch. Installation/progress pages were not reached. |
| xPhoton | New-canvas labels were truncated by a fixed column, modal buttons were left aligned, and English Image was shortened by a fixed menu width. | Blank and loaded image, Ctrl-N, Image menu and F1 About, Chinese/English. |
| Picturer | Zoom percentage and footer labels used independent fixed offsets. | Blank and loaded image, dimensions, zoom and filename. |
| XArchive | F1 rows used irregular spacing; the last row touched the buttons. Full line height now determines dialog rows and height. | Toolbar, directory headers/footer and F1 in both languages. |
| Gallery | Search/header/footer and rename input used independent offsets; filename and metadata spacing ignored their different line heights. | Two-image grid, Chinese album, selection, prefilled F2 rename and English image viewer. |
| Calculator and Launcher | Fresh captures were compared line by line with their existing rectangle-based layout; no additional source change was needed. | Calculator title/display/keypad; Chinese/English Launcher query and ten result rows. |

Task Manager's recorded header reference y is now 23 for title, summary and
buttons. English Performance measures 100px advance and has a 128px tab.
`Window Message Thread` is elided to `Window Messa...` with a 138px cell clip.
Calendar's Today reference y moves to 52 inside its actual 27px button row.
The About English value column moves from x252 to x272. The three-font File
Manager path test found ink exceeding both edges of its 20px content rectangle
at native size 11 in DejaVu and Xiaolai. Whole-run fitting now keeps the original
face at size 11 and those faces at size 10, with complete ink inside `[3, 23)`.
Xiaolai's Create Account button expands from 151 to 203px, retaining native size
13 and its complete label; the real first-account request succeeds.

The desktop stress case also exposed a horizontal caller-layout error: a long
label extended off the left screen edge and the next column's label overlapped
System. Six bare-desktop before/after captures pass 75 geometry/framebuffer
checks. Strong white pixels in the left-edge strip fall from 18/55/47 to zero
for original/DejaVu/Xiaolai. System/Trash retain native size 11 and reference
y105/215; measured-ink centering changes their x by at most 1px. The original
click/drag regression also passes. Evidence is in `desktop-labels/report.md`,
`desktop-labels/verification.json` and `desktop-labels/coordinates.csv`.

## Native system surfaces

The Skyglass caption was measured against its actual theme image and real normal
windows at three client widths (680, 440 and 240px). Its 27px frame contains a
shadow at rows 0–4 and strokes at rows 5 and 26; the independent text content band
is `[6, 26)`. Centering the former native size 11 within the entire frame placed
text about 2–3px too high and let glyphs/fog enter the shadow. The caption now uses
native size 10, derived from the 20px content band, and centers the calibrated
reference within that band. Fog follows the same band. This changes the caption
font size deliberately so accents and descenders fit the real content rectangle.

| Actual native observation | Before | After |
| --- | --- | --- |
| Caption reference center error, original / DejaVu / Xiaolai | −2 / −3 / −2.5px | 0 / 0.5 / 0px |
| Title replacement followed by an independent full refresh, original three widths | 15 / 9 / 8 pixels changed | 0 / 0 / 0 |
| DejaVu leading `j` / `(` coverage-mask position mismatches | 30 / 32 pixels | 0 / 0 |
| Selected `Agj` descender pixels outside the highlight, original | 4 | 0 |

Title replacement previously refreshed only 22 of the 27 frame rows. It now
publishes the complete caption, including its descenders. Captions also align the
visible ink at their 12px left padding: a negative-bearing `j` keeps its first
column, and a positive-bearing bracket does not gain an extra indent. This is a
caption-local policy; input fields retain logical pen placement so text, caret,
selection and hit testing share the same advances.

The real caption screenshots are compared with private complete glyph masks for
`j`, `Á` and `(` in all three fonts. The compositor's Foxland glass pass changes
partial-alpha intensities, so the screen comparison checks both the opaque black
stroke mask and coverage below RGB 224. It does not claim exact equality of faint
antialiasing values. All nine final position comparisons match; separate caption
checks verify that shadow rows and real window-button sprites remain unchanged.

Native input selection and caret now cover the full ascent/descent at the same
reference-centered baseline as the text, constrained to the input interior.
Before expanding that band, the test compares the entire unselected
`AV中文ÁÉÅgjpq` rendering with an unclipped private rendering. Original, DejaVu and
Xiaolai have 613, 925 and 882 ink pixels respectively, with zero missing, misplaced
or differently colored pixels and zero pixels outside the field. This validates
full glyph coverage at the existing baseline. The highlight band expands without
an extra baseline shift.

A further same-key notification update exposed a separate caller-width error:
the title could extend 6px into the actual close-button rectangle. Replacing only
the short title with a long title changed 28 pixels of that button in the original
font. Title fitting now uses its visible ink width and stops 8px before the close
rectangle; an explicit horizontal clip enforces that bound. Body wrapping, card
height and action-button geometry retain their independent layout rectangles.

The same three-font QEMU sessions exercise the production right-click menu through
real mouse callbacks, Pinyin preedit/candidates/preview through keyboard input,
two mixed-height notification cards and the top-bar highlight. Their screenshots
were reviewed for row alignment, descenders and neighboring controls. The probe
calibrates mouse scaling from a real client callback and requires the native menu
callback before capturing the menu. The compiled-out power-dialog implementation
and the unused native fallback dock initializer are source-reviewed only; they
are not reported as exercised production surfaces.

Final three-font evidence comprises 36 captures under
`/tmp/xj380-layout-audit/system-final-original-all/`, `system-final-dejavu-all/`
and `system-final-xiaolai-all/`. Long-title updates change 2367, 2730 and 1697
title pixels while changing zero close-button pixels in all three fonts.
Earlier before/after comparisons remain in `system-before-*/` and
`system-after-*/`. Each case retains its exact kernel/module/source hashes,
coordinate and pixel results, serial log, and screenshots. The final system probe
is `tests/system_text_runtime_probe.cpp`, driven by
`tests/run_system_text_qemu.py` with `--expect-centered --expect-leading
--expect-mask --expect-selection --expect-toast-title`. Alternate fonts are copied only into the
throwaway image. The runner removes copied disks, account data, font copies and
probe build products on exit; repository fonts and the installation image are not
modified.

## Evidence and reproduction

Evidence is retained outside the source tree under `/tmp/xj380-layout-audit/`.
`appui/report.md`, `appui/coordinates.csv`, `appui/coordinates.json` and
`appui/checks.json` describe 33 additional-application captures, 852 distinct
drawing calls and 22 captured-coordinate assertions. The `accepted/` directories
contain the final Task Manager, Calendar, Clock and About captures and row JSON.
`root-report/` indexes 23 captures, 938 drawing records and 31 assertions,
including the unchanged Calculator and Launcher checks.
`apps-final-report.json` indexes the primary File Manager, Login/setup and
Control Center audit: 69 captures, including 57 layout frames and 929 actually
visible text runs. `apps-before-after-coordinates.json` records the before/after
positions; `apps-visible-pixels-summary.json` records screenshot observations.
The final measured reference-center error and vertical ink overflow are zero
for these recorded, visible rectangle-based labels. Raw draw histories also
contain messages subsequently cleared by the application; those historical
calls are not classified as missing text in later frames.
The primary application and system runners retain their own PNG, serial, measured
row and pixel-analysis JSON beside each case.

Durable focused runners are `tests/run_app_text_audit.py` and
`tests/run_system_text_qemu.py`; use `--help` for case, language, font and artifact
options. They stage only cloned images and remove their temporary disk/build
fixtures. The native renderer's broader size/font matrix remains documented in
`TEXT_RENDERING_VERIFICATION.md`.

Canonical `ninja -f build.ninja all -j8` passes after regenerating `build.ninja`;
the final account-button and desktop-label changes are also rebuilt with
`ninja out/login.elf` and `ninja out/desktop.elf`.
Focused host checks cover the UI rectangle helpers,
Login lifecycle (including two users and top-half button clicks), File Manager
refresh/rename, Control Center transactions, native input/paint lifetime,
notifications, input settings, Installer UI, XArchive, Gallery and xPhoton. Across
these 15 test modules, 68 cases pass; the existing opt-in 4GiB XArchive test is
skipped. GUI test adapters use the real text ABI declarations and keep their
existing behavior assertions. Sanitizer-enabled harnesses retain ASan/UBSan.

Temporary images, copied fonts, account/permission fixtures, probe sources and
isolated build products are removed after capture. Screenshots, coordinate JSON/
CSV, logs, hashes and reports remain under the evidence directory. The production
image and font resources are unchanged; normal build outputs contain the fixes.

The screenshots cover the listed visible rows and interaction states. They do
not establish coverage of every possible filename, translation, application menu
or installer session. DejaVu's missing Han glyphs are treated as a coverage limit,
not as evidence of Chinese glyph alignment. Temporary account/permission fixtures
are confined to the copied images; no installation operation is submitted.
