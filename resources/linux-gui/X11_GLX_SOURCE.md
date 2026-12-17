# Optional X11 GLX runtime

This overlay pins Mesa 26.2.7's unchanged `libGLX_mesa.so.0`, EGL/GBM/DRI
components and their selected Linux ELF dependency closure. It is independent
of `tools/mesa_runtime.lock.json`: installing X11 GLX neither changes that lock
nor replaces its native-window demos. The base Xwayland 24.1.14 SHM profile is
verified by its own lock and installation manifest before installing this overlay.

`tools/x11_glx_runtime.lock.json` records archive URLs, archive/member SHA-256,
SONAME/DT_NEEDED, selected SDK headers, required notices and source revisions.
The libraries are dynamically replaceable Linux user-space objects. No Mesa,
LLVM, Xorg, DRM or GPL kernel implementation is linked into the kernel,
graphics module, XAPI or a proprietary native application. No archive install
scripts run. A locally installed host DSO is never a package input.

The added X11 libraries are `libXext` 1.3.7 (MIT), `libXxf86vm` 1.1.7 (its
permissive upstream COPYING), `libX11-xcb` 1.8.14 and libxcb 1.17.0's GLX,
DRI3, Present, SHM, RandR, Sync and XFixes libraries (X11/MIT notices). The
libXxf86vm and libxcb packages omit their license file; their exact upstream
COPYING files are retained separately. SDK Xlib headers come from libX11-devel
1.8.14, protocol headers from xorgproto 2026.1, and GL/GLX headers from
libglvnd-devel 1.7.0. Only those pinned headers build the first-party GLX probe.

The overlay also includes GLFW's dynamically loaded X11 dependencies:
libXcursor 1.2.3, libXi 1.8.4, libXinerama 1.1.6, libXrandr 1.5.5 and
libXrender 0.9.13 and its cursor dependency libXfixes 6.0.2. Their exact upstream COPYING files retain their permissive
MIT/X11 notices. Each DSO is an explicit closure root, since a missing dlopen
dependency would not be detected by traversing libGL's DT_NEEDED entries.
The already pinned base glibc package also supplies its librt/libpthread
compatibility DSOs needed by LWJGL's native objects; its package copyright and
LGPL source provenance are retained.

The selected Mesa build and dependency choices match the separately reviewed
Wayland profile: Mesa MIT/SGI-B-2.0/Apache-2.0/BSL-1.0, LLVM with its LLVM
exception and third-party notices, libelf LGPL-3.0-or-later, libsensors
LGPL-2.1-or-later, libzstd BSD-3-Clause, liblzma 0BSD, and GCC runtime libraries
with GCC-exception-3.1. Z3 preserves its own MIT license. The existing base glibc
runtime retains its LGPL and source records. Selected aliases expose only
virtio_gpu, swrast and the matching GBM backend; this overlay installs no Vulkan,
OpenCL, utilities or kernel drivers. Other Mesa aliases are not enabled.

Notices and the installed manifest reside in `/system/licenses/x11-glx`.
Reproducing/distributing a combined system must preserve the individual
components' source, replacement and notice obligations. The product's license
does not replace those licenses.

`IMAGE_MINECRAFT_CLIENT17=1` stages the verified base X11 profile before this
overlay in both the ext4 image and the installer system payload. Ordinary X11
launches use the existing SHM service.

Installing these libraries proves runtime integrity only. A real context,
actual renderer, GPU submission, buffer ownership and visible changing window
pixels need separate runtime evidence. The existing SHM service does not
provide DRI3 acceleration. With this overlay it can expose software GLX; that
result must not pass hardware acceptance. An explicit software-host VirGL
control verifies guest transport separately and never reports hardware success.
