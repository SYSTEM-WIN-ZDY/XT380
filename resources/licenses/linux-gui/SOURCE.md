# Native Wayland keymap data

`/system/resources/linux-gui/xkb-us-keymap` is an XKB text-format keymap generated
for `rules=evdev`, `model=pc105`, `layout=us`, empty variant and empty options.
The native service adds the required trailing NUL in a size-sealed memfd at runtime.
Each connection owns an independent copy because kernel write seals remain
unsupported; one client's writes cannot change another connection's keymap.
The checked-in file has 31,282 bytes and SHA-256
`e3499d4580e7ce0807e2b6116fde5e49a6f0a637e93ca97099034a20089bb2e9`.

Generation used the already reviewed xkeyboard-config 2.49 data subset and
libxkbcommon 1.13.2 as a separate host process. Their exact binary package hashes,
source revisions, input-file hashes and license references are recorded in
`xkeyboard-config/SOURCE.json` and `tools/vscode_graphics_runtime.lock.json`.
No libxkbcommon implementation is linked into the native OS, compositor or
Wayland service. Regeneration uses `xkb_context_new`, clears default include
paths, appends only `xkeyboard-config/selected-source`, compiles the names above
with `xkb_keymap_new_from_names`, and serializes with
`xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1)`.

The data retains its upstream terms. It is not relicensed as Apache-2.0.
`xkeyboard-config/COPYING` and `programmer-dvorak-license.html` are complete,
unchanged upstream notices. `xkeyboard-config/selected-source/` preserves all
53 reviewed input files, including their embedded copyright, public-domain
and other permission statements. The separate five-condition Programmer
Dvorak terms referenced by `symbols/us` are preserved even though only the
base US layout is generated. Unselected layouts and programs are not included.

Image and installer staging install this file and the complete
`xkeyboard-config/` notice directory under `/system/licenses/linux-gui/`.
This data-only staging is independent of the local VS Code acceptance runtime;
it does not enable distribution of Microsoft VS Code or the diagnostic DSOs.

## Original PNG MIME configuration

`resources/linux-gui/mime/` contains original Apache-2.0 PNG signature and glob
data for the explicitly requested local Linux desktop runtime. Its three data
files are hash-locked and installed at `/usr/share/mime/` only by the separate
acceptance runtime staging tool. They contain no imported shared-mime-info
database, implementation, image decoder or dynamically loaded plugin.

The selected GdkPixbuf 2.42.12 library already includes PNG decoding but uses
GIO MIME detection to select that decoder for GTK's embedded icon streams.
The original minimal magic record is documented in `resources/linux-gui/mime/README.md`. A real
GIO/GdkPixbuf stream-decoding test excludes host MIME directories and confirms
that this data is sufficient. The unchanged Linux DSO retains its own license;
this data does not change its terms or add it to native OS linkage.
