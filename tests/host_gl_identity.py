#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Query a real host EGL/OpenGL context used for QEMU's native GL display."""
import ctypes as c
import ctypes.util
import json
import os


def egl_identity():
    egl = c.CDLL(ctypes.util.find_library("EGL") or "libEGL.so.1")
    handle = c.c_void_p
    integer = c.c_int
    prototypes = {
        "eglGetDisplay": ([handle], handle),
        "eglInitialize": ([handle, c.POINTER(integer), c.POINTER(integer)], integer),
        "eglBindAPI": ([integer], integer),
        "eglChooseConfig": ([handle, c.POINTER(integer), c.POINTER(handle), integer, c.POINTER(integer)], integer),
        "eglCreatePbufferSurface": ([handle, handle, c.POINTER(integer)], handle),
        "eglCreateContext": ([handle, handle, handle, c.POINTER(integer)], handle),
        "eglMakeCurrent": ([handle, handle, handle, handle], integer),
        "eglGetProcAddress": ([c.c_char_p], handle),
        "eglDestroyContext": ([handle, handle], integer),
        "eglDestroySurface": ([handle, handle], integer),
        "eglTerminate": ([handle], integer),
    }
    for name, (arguments, result) in prototypes.items():
        function = getattr(egl, name)
        function.argtypes, function.restype = arguments, result
    display = egl.eglGetDisplay(None)
    major, minor = integer(), integer()
    if not display or not egl.eglInitialize(display, c.byref(major), c.byref(minor)):
        raise RuntimeError("cannot initialize the host's default EGL display")
    surface = context = None
    try:
        attributes = (integer * 7)(0x3033, 1, 0x3040, 8, 0x3024, 8, 0x3038)
        config, count = handle(), integer()
        if not egl.eglBindAPI(0x30a2) or not egl.eglChooseConfig(display, attributes, c.byref(config), 1,
                                                               c.byref(count)) or count.value != 1:
            raise RuntimeError("host EGL has no desktop OpenGL pbuffer configuration")
        size = (integer * 5)(0x3057, 16, 0x3056, 16, 0x3038)
        end = (integer * 1)(0x3038)
        surface = egl.eglCreatePbufferSurface(display, config, size)
        context = egl.eglCreateContext(display, config, None, end)
        if not surface or not context or not egl.eglMakeCurrent(display, surface, surface, context):
            raise RuntimeError("cannot make the host OpenGL context current")
        function = egl.eglGetProcAddress(b"glGetString")
        if not function:
            raise RuntimeError("host OpenGL glGetString is unavailable")
        get_string = c.CFUNCTYPE(c.c_char_p, c.c_uint)(function)
        result = {name: (get_string(token) or b"").decode(errors="replace") for name, token in (
            ("vendor", 0x1f00), ("renderer", 0x1f01), ("version", 0x1f02))}
        software = ("llvmpipe", "softpipe", "swrast", "software rasterizer", "swiftshader")
        result["hardware_renderer"] = bool(result["renderer"]) and not any(
            marker in result["renderer"].lower() for marker in software)
        result["egl_version"] = [major.value, minor.value]
        return result
    finally:
        egl.eglMakeCurrent(display, None, None, None)
        if context: egl.eglDestroyContext(display, context)
        if surface: egl.eglDestroySurface(display, surface)
        egl.eglTerminate(display)


def identity():
    # Measure the selected SDL backend; QEMU's GL renderer can differ between
    # X11/GLX and Wayland/EGL even when both backends create a context.
    video_driver = os.environ.get('SDL_VIDEODRIVER', 'x11')
    sdl = c.CDLL(ctypes.util.find_library("SDL2-2.0") or "libSDL2-2.0.so.0")
    pointer = c.c_void_p
    prototypes = {
        "SDL_VideoInit": ([c.c_char_p], c.c_int),
        "SDL_VideoQuit": ([], None),
        "SDL_GL_SetAttribute": ([c.c_int, c.c_int], c.c_int),
        "SDL_CreateWindow": ([c.c_char_p, c.c_int, c.c_int, c.c_int, c.c_int, c.c_uint], pointer),
        "SDL_DestroyWindow": ([pointer], None),
        "SDL_GL_CreateContext": ([pointer], pointer),
        "SDL_GL_DeleteContext": ([pointer], None),
        "SDL_GL_MakeCurrent": ([pointer, pointer], c.c_int),
        "SDL_GL_GetProcAddress": ([c.c_char_p], pointer),
        "SDL_GetError": ([], c.c_char_p),
    }
    for name, (arguments, result) in prototypes.items():
        function = getattr(sdl, name)
        function.argtypes, function.restype = arguments, result
    if sdl.SDL_VideoInit(video_driver.encode()):
        raise RuntimeError("cannot initialize SDL/" + video_driver + ": " + sdl.SDL_GetError().decode())
    window = context = None
    try:
        for attribute, value in ((17, 3), (18, 3), (21, 1), (5, 1)):
            if sdl.SDL_GL_SetAttribute(attribute, value):
                raise RuntimeError("cannot request the host OpenGL profile")
        window = sdl.SDL_CreateWindow(b"XJ380 GPU verification", 0x2fff0000, 0x2fff0000, 16, 16, 2 | 8)
        if window: context = sdl.SDL_GL_CreateContext(window)
        if not window or not context or sdl.SDL_GL_MakeCurrent(window, context):
            raise RuntimeError("cannot create SDL/OpenGL context: " + sdl.SDL_GetError().decode())
        function = sdl.SDL_GL_GetProcAddress(b"glGetString")
        if not function: raise RuntimeError("SDL/OpenGL glGetString is unavailable")
        get_string = c.CFUNCTYPE(c.c_char_p, c.c_uint)(function)
        result = {name: (get_string(token) or b"").decode(errors="replace") for name, token in (
            ("vendor", 0x1f00), ("renderer", 0x1f01), ("version", 0x1f02))}
        result["hardware_renderer"] = bool(result["renderer"]) and not any(
            marker in result["renderer"].lower() for marker in
            ("llvmpipe", "softpipe", "swrast", "software rasterizer", "swiftshader"))
        result["context_backend"] = "SDL2/" + video_driver + " OpenGL core"
        result["sdl_video_driver"] = video_driver
        return result
    finally:
        if context: sdl.SDL_GL_DeleteContext(context)
        if window: sdl.SDL_DestroyWindow(window)
        sdl.SDL_VideoQuit()


if __name__ == "__main__":
    print(json.dumps(identity(), indent=2))
