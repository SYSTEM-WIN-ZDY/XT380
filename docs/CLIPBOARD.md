# XJ380 product clipboard

The clipboard belongs to XJ380. Its storage is linked from `kernel/clipboard.cpp`
through `tools/kernel_provider.json`; its window/control integration lives in
`graphics/clipboard.cpp`. It does not require changes to the OpenXJ380 provider.

## Application contract

Include `xclipboard.h` or the ordinary `xapi.h`/`x3api.h`. The standalone C ABI
is duplicated in `include/xclipboard.h` and `user/xapi/include/xclipboard.h`;
the clipboard tests require these files to remain identical. This header defines
the new clipboard message kinds and input-control selection API.

Window message IDs share one namespace: `MSG_ANIMATION` is 17, `MSG_EDIT` is 18,
and `MSG_PASTE` is 19. Animation and clipboard notifications can therefore share
one window callback without inspecting or guessing the payload's meaning.

Earlier clipboard headers incorrectly assigned 17 to `MSG_PASTE`, colliding with
the existing animation notification. Rebuild the graphics module and clipboard
applications (including Busyterm) together with the corrected headers. There is
no legacy alias for paste message 17 because it cannot be distinguished from an
animation notification. Clipboard structure versions and syscall numbers are
unchanged.

1. Create a window, install its message callback, then call
   `xapi_ClipboardAttach(window, XCLIP_STANDARD, format_mask)`.
2. Copy with `xapi_ClipboardSetText(text, bytes)` or
   `xapi_ClipboardSetData(&offer)`. All representations of one logical selection
   are published atomically. A positive return value is its revision; negative
   values are errors. Text lengths exclude the NUL. An empty text value is valid.
3. Ctrl+V or `xapi_RequestPaste(window, control)` fixes the clipboard snapshot
   and target, then delivers `MSG_PASTE`: `hData` is the request ID and `lData`
   is the control ID. A positive `RequestPaste` result is that request ID.
4. The application checks `xapi_GetPasteInfo(request, &info)`, including the
   target window/control, then calls `xapi_ReadPaste(request, format, buffer,
   capacity)`. Reads return the byte count and do not append a NUL. Insufficient
   capacity returns `-ENOSPC` without writing. A user-memory fault can produce
   a partial buffer copy; discard the buffer after any read error.
5. Always call `xapi_FinishPaste(request, 0)` after success, failure or rejection.
   Keep UI edits on the application's UI thread, in message order.

Ctrl+C, Ctrl+X and Ctrl+A are delivered as `MSG_EDIT` for attached custom
controls. Here `hData` is `XCLIP_EDIT_COPY`, `XCLIP_EDIT_CUT` or
`XCLIP_EDIT_SELECT_ALL`; `lData` is another lifetime-bound request ID. Inspect
it with `GetPasteInfo`, perform the edit on its target, then finish it. These
requests have no payload and work before the first copy. A cut deletes its
selection only after publishing succeeds. Attached applications must use these
commands instead of processing the same clipboard shortcuts twice.

The router consumes the shortcut's generated character and repeated keydowns,
so Ctrl+V neither inserts a literal `v` nor duplicates the paste. Modifier key
releases still reach applications. Ctrl+Insert, Shift+Insert and Shift+Delete
are supported for standard controls. Custom windows register their accepted
formats and shortcut profile explicitly.

Ctrl state is tracked with the normal `MSG_KEYDOWN`/`MSG_KEYUP` edges. The old
`MSG_SPCHAR(0x9d)` Ctrl-release event is removed: 0x9d is also the Down key.
Terminals use the same key edges and the public XAPI key codes, including
function/navigation keys. Ordinary terminal input and paste share one ordered
main-thread queue, so typing cannot overtake a queued paste.

The source application can exit after publishing. Later copies do not change
queued requests. Finishing, expiry, window destruction, process exit and login
session changes revoke requests. Expired/revoked IDs return `-ESTALE`; they never
silently read the newest clipboard. IDs are monotonically allocated rather
than reusing slot indices.

## XAPI text controls

Standard XAPI input boxes handle clipboard operations without application
callbacks. A successful native `RequestPaste` returns zero instead of queuing
an application message. Native and custom handlers never insert the same paste
twice.

Native controls support mouse positioning/drag selection, Shift+Left/Right,
Shift+Home/End, Ctrl+A, copying and cutting selected text, and replacing a
selection by typing or pasting. UTF-8 offsets remain at scalar boundaries.
Selection highlighting uses the font's measured widths and the existing
horizontal viewport.

`xapi_TextInputGetSelection`/`SetSelection` expose directional anchor/cursor byte
offsets. Use the existing `GetTextInputBox` with those offsets to inspect the
selected text. `xapi_TextInputSetFlags` enables `XTEXT_READ_ONLY` and
`XTEXT_PASSWORD`. Password fields render masked characters, disable copying and
cutting, and exclude text from the IME engine. They still accept pasted text.
Read-only fields permit selection/copy and reject modifications. Selection and
flag APIs validate the calling process's window ownership.

Single-line pastes normalize CRLF, CR, LF and tabs to spaces and reject other
control characters. The existing 255-byte input-box capacity is preserved.
Capacity and validity checks precede selection deletion: failed pastes preserve
both the original text and selection. An application can use `RequestPaste`'s
negative result to display an error for a menu operation.

## Formats and limits

| Format | Representation |
| --- | --- |
| `XCLIP_TEXT` | Strict UTF-8 bytes, with no embedded NUL; up to 1 MiB. |
| `XCLIP_RGBA8` | `XClipImage`, followed by straight-alpha RGBA pixels, top row first; stride equals width * 4; each dimension is at most 8192, with at most 8,388,608 pixels. |
| `XCLIP_FILES` | `XClipFiles`, an array of `XClipPath` offset/length records, and absolute canonical NUL-terminated UTF-8 paths. The path length includes the NUL. File contents are not stored in the clipboard. |

An offer has at most eight unique representations and 64 MiB of payload in
total. All active, staged and retained snapshots share a 128 MiB memory budget.
There are 128 request slots, with at most eight outstanding requests per process.
These limits bound clipboard resources, not application launches. Ordinary
requests expire after 30 seconds; allocation, validation and resource failures
leave the previous clipboard unchanged.

The service validates sizes, formats, overflow, UTF-8, image geometry and file
path records before publication. It copies all input bytes and retains no user
pointers. Its spin lock protects metadata/refcounts only: allocation, user
copies, reclamation, rendering and message delivery happen after unlocking.

The initial policy is a trusted local application model: explicit clipboard
syscalls require the effective user to match the current logged-in user.
Login/first-account activation clears the clipboard and revokes old requests.
This is account isolation, not a same-user application sandbox or a browser
website clipboard API.

## Application integration

- Texter supports text copy/cut/paste, Ctrl+A, mouse selection and Shift-based
  selection. Paste preserves UTF-8 and normalizes CRLF to LF.
- Browser integration covers its URL and Find input fields, including selection
  replacement. Web-page selection is a separate rendering-engine feature.
- xPhoton publishes selected RGBA pixels and imports snapshot data as one
  normal undoable edit. Its private canvas is a working buffer, not the source
  used for a later paste. Screenshots also publish selected pixels before the
  screenshot process exits.
- File manager publishes file references plus a plain-text path fallback. The
  existing UI selects one item; it explicitly rejects incoming lists with more
  than one item. It checks destination conflicts and directory recursion before
  touching files.
- Busyterm uses the `XCLIP_TERMINAL` profile: Ctrl+Shift+C/V copy a mouse-selected
  screen region or paste through the PTY. Ctrl+C keeps its terminal behavior.
  Selection/libvterm reads and clipboard paste I/O run on its main thread.
  Terminal output/resize invalidates screen selections. Paste handles short
  writes and never adds an extra Enter.

For a file move, the receiver must call `xapi_ClipboardClaimMove(request)` before
changing the filesystem. Only one request can claim a particular snapshot.
Finish with `XCLIP_FINISH_MOVED` only after a successful move. This consumes that
move snapshot and clears the clipboard only if it still contains that revision.
A later copy is preserved. Claimed moves do not expire or lose their lease when
their window closes; the worker must finish, or process exit reclaims the lease.
Failed moves finish with zero and retain the pending clipboard content. The
file manager falls back from rename to copy/delete only for `-EXDEV`, and does
not delete a source after a failed copy. Filesystem moves are not power-failure
transactions; incomplete destinations may need manual cleanup after an I/O error.

## Verification

Host tests exercise the production service and input control with ASan/UBSan,
allocation/user-copy faults, immutable snapshots, cross-process ticket ownership,
revocation, move exclusion, concurrent publishers/readers, invalid formats and
UTF-8, input capacity, selection and protected controls. The routing test runs
the actual shortcut router and verifies terminal Ctrl+C and repeat suppression.
Existing screenshot and xPhoton harnesses cover the new image exchange.

Run the root Ninja build, the clipboard/text-control/screenshot/xPhoton tests,
then boot through the GUI login in QEMU. `tests/clipboard_runtime_probe.cpp` is a
manual GUI probe to link with the ordinary XAPI runtime, stage in a disposable
image, and launch after login. Click its window once to start with a focused
receiver. It reports `[clipboard-runtime]` results on serial
for publisher exit, queued messages, frozen data, ownership, revocation, native
selection replacement and failed-paste preservation. Follow with real mouse/
keyboard copy and paste across native controls, Texter and xPhoton instances.
