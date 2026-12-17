"""Read an owned test application's X11 window pixels (including a GL scanout).

QEMU 6.2 screendump reads a CPU DisplaySurface; its GL texture scanout can have
an unpopulated CPU surface. Capture the actual realized window for that case.
No keyboard, pointer, focus, or window-state changes are made.
"""
import ctypes as c
import ctypes.util
import os


class XImage(c.Structure):
    _fields_ = [("width", c.c_int), ("height", c.c_int), ("xoffset", c.c_int), ("format", c.c_int),
                ("data", c.c_void_p), ("byte_order", c.c_int), ("bitmap_unit", c.c_int),
                ("bitmap_bit_order", c.c_int), ("bitmap_pad", c.c_int), ("depth", c.c_int),
                ("bytes_per_line", c.c_int), ("bits_per_pixel", c.c_int), ("red_mask", c.c_ulong),
                ("green_mask", c.c_ulong), ("blue_mask", c.c_ulong)]


class XWindowAttributes(c.Structure):
    _fields_ = [("x", c.c_int), ("y", c.c_int), ("width", c.c_int), ("height", c.c_int),
                ("border", c.c_int), ("depth", c.c_int), ("visual", c.c_void_p), ("root", c.c_ulong),
                ("window_class", c.c_int), ("bit_gravity", c.c_int), ("win_gravity", c.c_int),
                ("backing_store", c.c_int), ("backing_planes", c.c_ulong), ("backing_pixel", c.c_ulong),
                ("save_under", c.c_int), ("colormap", c.c_ulong), ("map_installed", c.c_int),
                ("map_state", c.c_int), ("all_events", c.c_long), ("events", c.c_long),
                ("no_propagate", c.c_long), ("override_redirect", c.c_int), ("screen", c.c_void_p)]


def capture_pid(pid):
    if not os.environ.get("DISPLAY"):
        raise RuntimeError("DISPLAY is required to capture the actual GL display window")
    library = ctypes.util.find_library("X11")
    if not library:
        raise RuntimeError("libX11 is required for GL display observation")
    x = c.CDLL(library)
    window, atom, display = c.c_ulong, c.c_ulong, c.c_void_p
    x.XOpenDisplay.argtypes, x.XOpenDisplay.restype = [c.c_char_p], display
    x.XCloseDisplay.argtypes = [display]
    x.XDefaultRootWindow.argtypes, x.XDefaultRootWindow.restype = [display], window
    x.XInternAtom.argtypes, x.XInternAtom.restype = [display, c.c_char_p, c.c_int], atom
    x.XQueryTree.argtypes = [display, window, c.POINTER(window), c.POINTER(window),
                            c.POINTER(c.POINTER(window)), c.POINTER(c.c_uint)]
    x.XGetWindowProperty.argtypes = [display, window, atom, c.c_long, c.c_long, c.c_int, atom,
                                    c.POINTER(atom), c.POINTER(c.c_int), c.POINTER(c.c_ulong),
                                    c.POINTER(c.c_ulong), c.POINTER(c.c_void_p)]
    x.XGetGeometry.argtypes = [display, window, c.POINTER(window), c.POINTER(c.c_int), c.POINTER(c.c_int),
                              c.POINTER(c.c_uint), c.POINTER(c.c_uint), c.POINTER(c.c_uint), c.POINTER(c.c_uint)]
    x.XGetWindowAttributes.argtypes = [display, window, c.POINTER(XWindowAttributes)]
    x.XGetImage.argtypes = [display, window, c.c_int, c.c_int, c.c_uint, c.c_uint, c.c_ulong, c.c_int]
    x.XGetImage.restype = c.POINTER(XImage)
    x.XDestroyImage.argtypes = [c.POINTER(XImage)]
    x.XFree.argtypes = [c.c_void_p]
    x.XSetErrorHandler.argtypes, x.XSetErrorHandler.restype = [c.c_void_p], c.c_void_p
    connection = x.XOpenDisplay(None)
    if not connection:
        raise RuntimeError("Cannot connect to X11 for GL display observation")
    # A GL/hidden window can reject GetImage. Keep the VM cleanup path alive on X errors.
    on_error = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_void_p)(lambda _display, _event: 0)
    previous_handler = x.XSetErrorHandler(c.cast(on_error, c.c_void_p))
    try:
        pid_atom = x.XInternAtom(connection, b"_NET_WM_PID", 1)
        if not pid_atom:
            return None
        pending = [x.XDefaultRootWindow(connection)]
        matches = []
        seen = set()
        while pending and len(seen) < 8192:
            candidate = pending.pop()
            if candidate in seen:
                continue
            seen.add(candidate)
            actual, form, items, left, data = atom(), c.c_int(), c.c_ulong(), c.c_ulong(), c.c_void_p()
            status = x.XGetWindowProperty(connection, candidate, pid_atom, 0, 1, 0, 0,
                                          c.byref(actual), c.byref(form), c.byref(items), c.byref(left), c.byref(data))
            if data.value:
                try:
                    if status == 0 and form.value == 32 and items.value == 1 and c.cast(
                            data, c.POINTER(c.c_ulong))[0] == pid:
                        matches.append(candidate)
                finally:
                    x.XFree(data)
            root, parent, children, count = window(), window(), c.POINTER(window)(), c.c_uint()
            if x.XQueryTree(connection, candidate, c.byref(root), c.byref(parent), c.byref(children), c.byref(count)):
                pending.extend(children[i] for i in range(count.value))
                if children:
                    x.XFree(children)
        if not matches:
            return None
        # The top-level QEMU window has the largest drawable area among its PID-tagged windows.
        largest = None
        for candidate in matches:
            attributes = XWindowAttributes()
            if not x.XGetWindowAttributes(connection, candidate, c.byref(attributes)) or attributes.map_state != 2:
                continue
            root, xx, yy = window(), c.c_int(), c.c_int()
            width, height, border, depth = (c.c_uint() for _ in range(4))
            if x.XGetGeometry(connection, candidate, c.byref(root), c.byref(xx), c.byref(yy), c.byref(width),
                              c.byref(height), c.byref(border), c.byref(depth)):
                if not largest or width.value * height.value > largest[1] * largest[2]:
                    largest = (candidate, width.value, height.value)
        if not largest or not largest[1] or not largest[2]:
            return None
        candidate, width, height = largest
        image = x.XGetImage(connection, candidate, 0, 0, width, height, c.c_ulong(-1), 2)
        if not image:
            return None
        try:
            layout = image.contents
            if layout.bits_per_pixel not in (24, 32) or layout.xoffset:
                raise RuntimeError("Unsupported X11 capture layout")
            stride = layout.bits_per_pixel // 8
            raw = c.string_at(layout.data, layout.bytes_per_line * height)
            masks = [layout.red_mask, layout.green_mask, layout.blue_mask]
            shifts = [(mask & -mask).bit_length() - 1 for mask in masks]
            assert all(mask >> shift == 255 for mask, shift in zip(masks, shifts))
            output = bytearray(width * height * 3)
            endian = "little" if layout.byte_order == 0 else "big"
            for y in range(height):
                for xx in range(width):
                    offset = y * layout.bytes_per_line + xx * stride
                    value = int.from_bytes(raw[offset:offset + stride], endian)
                    target = (y * width + xx) * 3
                    for channel, shift in enumerate(shifts):
                        output[target + channel] = (value >> shift) & 255
            return width, height, bytes(output), int(candidate)
        finally:
            x.XDestroyImage(image)
    finally:
        x.XCloseDisplay(connection)
        x.XSetErrorHandler(previous_handler)
