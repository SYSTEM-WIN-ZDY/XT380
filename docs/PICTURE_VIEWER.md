# Picture viewer

`user/picturer/picturer.cpp` is the native image viewer. It uses an independently
resizable window, an aspect-preserving canvas, a toolbar, and an information bar.
Opening the application without a file displays an Open action.

## Controls

| Action | Mouse | Keyboard |
| --- | --- | --- |
| Open an image | Open button | Ctrl+O |
| Previous / next image | Left / right toolbar buttons | Left / Right |
| Zoom | Wheel, minus / plus buttons, or slider | Minus / Plus |
| Fit image to the window | Fit button | 0, including Ctrl+0 |
| Actual size | 100% button | 1, including Ctrl+1 |
| Toggle fit / actual size | Double-click the canvas | |
| Pan a magnified image | Hold and drag the left button | |
| Cancel a drag and return to fit | | Escape |

Wheel zoom preserves the source point under the last known canvas pointer
position. Toolbar/keyboard zoom uses the canvas center. Manual zoom spans
10%–800%; fit can go below 10% for large images. Fit never enlarges small images.
At 100%, source pixels align with display pixels, including odd image sizes.

Fit mode follows window resizing and maximization. Manual mode preserves the
center of the viewed area, subject to image boundaries. An image smaller than
the canvas is centered; a larger image cannot be dragged completely off-screen.
Transparent pixels are composited over a checkerboard.

## Files and failures

The viewer accepts PNG, JPG/JPEG, and BMP extensions without regard to case.
It scans the opened file's directory, excludes subdirectories, and sorts names
naturally: `2.jpg` precedes `10.jpg`. Previous and next stop at the list ends.
Switching images returns to fit mode. A failed or deleted image keeps its place
in the list so the user can continue navigating. Directory enumeration errors
leave the available entries and report an incomplete list.

The legacy desktop association passes the image as `argv[0]`; the normal
executable-plus-image form is also accepted. Relative paths are resolved against
the application's working directory. Paths are bounded to 1023 bytes.

Compressed input is limited to 64 MiB, the native RGBA cache to 128 MiB, and each
image dimension to 32768 pixels. Admission also accounts for temporary decoder
and kernel buffers using available system memory. The viewport buffer is bounded
to 64 MiB. Allocation and decode failures are displayed in the window.

## Rendering and input ownership

The main application thread owns the directory list, decoded image, geometry,
and viewport buffer. The XAPI message callback publishes complete events through
an atomic ring. A bounded batch prevents continuous mouse input from starving
painting; queued navigation requests are combined before loading an image.
Zoom and pan resample only the visible viewport, without reading or decoding
the file again. Filtering interpolates premultiplied alpha before compositing,
and opaque RGBA is uploaded through `xapi_WriteBufferA`.

`GetPictureSize` reads metadata with `stbi_info_from_memory` before allocating a
decoded image. Native-size `LoadPicture` copies the decoded pixels directly.
Both operations retain the existing recoverable image decoder mutex.

The mouse driver sends the existing `MSG_LBUTTONUP` event to the pressed window,
including releases outside its client area. Coordinates are signed client
coordinates encoded in the message's integer fields. This edge ends panning and
slider dragging. The existing hit-tested `MSG_LBUTTON` click behavior is retained.
The press owner survives focus changes and is cleared when its window is deleted.
This does not introduce a general pointer-capture API; motion beyond the client
area is reflected when the release event arrives.

## Validation

```sh
python3 -m unittest discover -s tests -p test_picturer.py -v
python3 tools/gen_ninja.py --out build.ninja
ninja -f build.ninja all
```

Host tests execute the real geometry, renderer, natural sorter, application
navigation, callback ring, metadata query, and mouse-release helper with address
and undefined-behavior sanitizers. XAPI calls are mocked for application tests;
graphical interaction still requires QEMU.

In QEMU, verify a landscape image, a portrait image, transparency, a corrupt
file, repeated switching, pointer-centered zoom, actual size, resizing,
maximization/restoration, a release outside the window, Open/cancel, and multiple
viewer windows. Include normal desktop login and application launching in the
regression pass.
