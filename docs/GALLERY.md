# Gallery

Gallery is a native XAPI application installed at
`/apps/builtin/gallery/gallery.elf`. Find **相册**, **Gallery**, `photos`,
`xiangce`, or `zhaopian` in the launcher, or open it in the control center's
Media category. Its window adapts between sidebar and bottom navigation.

## Consent and isolation

The authenticated process owner's `/users/<username>/picture` directory is
the photo library. Gallery displays its welcome screen, then requests
`XSPT_ReadPicture` through the trusted system dialog. Before approval it does
not enumerate the library, read images, generate thumbnails, or show cached
filenames/counts. Refusal leaves the welcome screen locked.

Writing requests `XSPT_WritePicture`. Removing or renaming entries requests
`XSPT_DeletePicture`. Import and edited-copy saving use a temporary file and
rename, so they require both write and delete grants. Moving to/from recently
deleted also requires both. Permanent deletion and removing an empty album
need delete permission; they do not require write permission. Refusing a
mutation leaves browsing and filename search available.

Ordinary Visitor launch is sufficient; Gallery never requests an elevated
user type. External import sources are independently preflighted with
`xj380_ensure_file_access`; the system picker grants no file-content access.
Optional language reads run with automatic permission prompts disabled, and
the window icon is installed in the application's own directory.

Approvals and refusals persist per account and canonical executable path.
The current system has no public special-permission reset/revoke interface.
Gallery does not offer a misleading reauthorization button after EACCES or
edit the kernel-owned permission store. Transient authorization/storage errors
offer retry. See [PERMISSIONS.md](PERMISSIONS.md).

## Browsing and management

- Photos shows a recursive image grid grouped by UTC file modification date.
  Albums shows immediate subdirectories and photos in the selected album.
  Hidden names, `.gallery`, symbolic links, and non-image files are excluded.
- PNG, JPG/JPEG and BMP extensions are accepted case-insensitively. Date and
  natural filename sorting are available; `2.jpg` sorts before `10.jpg`.
- The search box matches the real filename, including its extension, with
  ASCII case folding and UTF-8 substring matching. Search is debounced and
  does not decode images. In Albums, Search all widens the search to the
  whole live library. Recently deleted has its own search scope.
- Click a photo to open it. Use Select or Ctrl-click for management; Ctrl+A
  selects the current results. F2 renames the one selected item. Delete opens
  a confirmation. Albums can be created, renamed, and removed when empty.
- Import copies one image selected by the system picker into the current
  album (or the root in Photos). Existing names receive a numbered suffix;
  originals are preserved. Move to offers a scrollable album chooser.
- Recently deleted stores each photo in a unique `.gallery/trash/<slot>/`
  directory with a versioned `origin` record. Restore validates that record,
  recreates missing album directories, and numbers name conflicts. Invalid
  recovery records never select a destination outside the library; the photo
  can still be permanently deleted. Cleanup is manual, with explicit
  confirmation for permanent deletion and emptying.

File operations reject traversal components, reserved hidden names, unsupported
photo extensions, and symlinks in managed paths. A batch reports completed
and failed items; it is not an all-or-nothing transaction. Refresh (F5) detects
changes made by other applications.

## Viewing and editing

The viewer supports previous/next, wheel zoom, pointer-centered zoom, dragging,
fit (`0`) and actual pixels (`1`). Left/Right switch within the current results.
Images that fail to load remain navigable. Use Back or Escape to return.

Rotate, horizontal flip, and drag-to-select Crop are implemented in-process
using xPhoton's existing rasterizer. Apply crop commits the selection.
Undo/Redo (`Ctrl+Z` / `Ctrl+Y`) retain xPhoton's bounded transactional history.
Save copy (`Ctrl+S`) writes a new PNG and never overwrites the original.
Navigating away from unsaved edits asks to save a copy, discard, or cancel.

The native window-frame close button currently terminates the process without
a cancellable close notification, as with xPhoton. Save edits before using
that button; the in-application navigation prompt cannot intercept it.

## Resource and storage bounds

Scanning processes at most 32 directory entries per UI iteration, with a
32-level traversal stack and 32768-item ceiling. The callback publishes into
a bounded atomic queue and never waits for the UI during consent/FileDialog.
Queue overflow cancels input gestures. Main-thread ownership keeps image,
index, layout, and history lifetimes out of the callback thread.

The 64-entry memory-only LRU thumbnail cache uses at most 128 x 128 RGBA pixels
per entry (4 MiB pixel storage). Viewing does not need write permission or
create an on-disk cache. One visible thumbnail is decoded per iteration.
Files are limited to 64 MiB, native images to 128 MiB RGBA, and dimensions to
32768 pixels, with additional free-memory admission. The viewer uploads
24-row strips instead of allocating a full-window framebuffer. Editing is
limited to 8192 pixels per side and 8388608 pixels total by the shared canvas.

Import/save write and sync a sibling temporary file before publishing it.
An O_EXCL destination reservation prevents cooperating Gallery instances
from overwriting each other's files. XJ380 rename removes existing targets,
so only Gallery's own empty reservation is replaced. Short/interrupted writes,
sync errors and failed renames preserve the original. A failed cleanup reports
the retained recovery pathname. These operations do not promise crash-atomic
publication or arbitrary host power-loss durability.

Native mkdir can succeed for an existing directory. Trash identifiers therefore
include time, PID and sequence, reject existing slots, and exclusively create
their `origin` record. Directory renaming holds an exclusive hidden
`.gallery-reserve-*.lock` marker until publication; other Gallery mutations
respect that reservation. Failed cleanup reports retained markers for recovery.

Gallery links unchanged repository-vendored LodePNG through xPhoton's
encoder wrapper. Its license is staged under `/system/licenses/gallery/`.

## Validation

```sh
python3 -m unittest discover -s tests -p test_gallery.py -v
python3 -m unittest discover -s tests -p test_image_layout.py -v
python3 tools/gen_ninja.py --out build.ninja
ninja -f build.ninja all
```

Host harnesses exercise the real library and GUI with sanitizers, mocked XAPI,
and file-operation fault injection. QEMU validation must additionally cover
first consent, remembered refusal after restart, read-only browsing, Chinese
IME filenames, source permissions, multi-selection, failed saves, restore
conflicts, window resize, and normal login/application launching. Build success
does not validate those system interactions.

### Recorded smoke check: 2026-10-31

The full Ninja build, native FAT32 image build, Gallery sanitizer harnesses,
special-permission persistence tests, and full/installer layout tests passed.
QEMU with four TCG CPUs and 2 GiB RAM verified normal login/launcher startup,
separate read/write/delete consent, remembered read approval and refusal after
reboot, live filename search, album creation, four-photo batch deletion and
restoration with zero failures, and external desktop-image import through the
system picker with independent source consent. Imported/source bytes matched.
An 84 x 64 PNG was rotated and saved as a 64 x 84 PNG copy; the original bytes
remained unchanged. The generated image also booted through fresh account setup
and Gallery's first-use read consent in a disposable snapshot, without saving
the test account into the delivered image.
