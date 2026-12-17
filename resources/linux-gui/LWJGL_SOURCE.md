# Optional Minecraft LWJGL graphics runtime

This profile contains the unchanged LWJGL 3.3.2 core, GLFW and OpenGL JARs and
Linux x86-64 native libraries listed by Minecraft 1.20.4's official version
metadata. Archive SHA-1/length are checked against that metadata; the metadata,
every artifact, selected native member and upstream notice also have pinned
SHA-256 identities. No host library is copied and no third-party source is edited.

The native GLFW library identifies commit
`9a87635686c7fcb63ca63149c5b179b85a53a725`; the lock retains that exact source
archive. It reports GLFW 3.4.0 with both X11 and Wayland. The X11 probe explicitly
requests `GLFW_PLATFORM_X11`, so an available Wayland service cannot conceal a
broken X11 path. The LWJGL source drop is tag 3.3.2; its core native archive
additionally records native build commit `4f9767cd5eb87c0e682ec5107b3601bc409d93a9`.

LWJGL is BSD-3-Clause, GLFW uses the zlib license, and the included libffi,
liburing and Khronos notices are MIT. The liburing io_uring interface header
offers `(GPL-2.0 WITH Linux-syscall-note) OR MIT`; this profile selects MIT.
The selected libraries are dynamically replaceable Linux user-space libraries.
None are linked into the kernel, graphics module, XAPI or a native application.
Other LWJGL modules, including audio, jemalloc, image loaders and Vulkan, are not
installed by this graphics-only profile. Minecraft assets and the client JAR
are also outside this profile.

The GLX runtime is independently verified before staging these modules. Its
explicit closure roots include the X11 monitor, cursor and input libraries
which GLFW loads dynamically. The Wayland closure includes EGL, the Wayland
client, EGL window and cursor libraries, and libxkbcommon. The LWJGL lock
pins Void's MIT-licensed libxkbcommon 1.13.2 and its notice. The cursor library
and XKB Compose data come from the pinned Wayland and libX11 packages in the
base GLX lock. Their notices are installed under `/system/licenses/x11-glx`.
GPU rendering, displayed pixels, input, and resource cleanup are checked in
the guest.
