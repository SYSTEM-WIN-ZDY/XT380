# Minecraft Java 1.20.4 Linux client inputs

The separate client profile uses the unchanged Mojang client JAR, Java libraries,
native library JARs and assets named by the official version document. The
document is pinned by length, SHA-1 and SHA-256 in `runtime.lock.json`; each
download must match its document's official URL, length and SHA-1. Installed
files additionally record SHA-256 identities. Original JARs retain their license
notices. None of these implementations is linked into the kernel, graphics
module, XAPI or proprietary native applications.

Minecraft remains governed by its original EULA and software terms. Fetching or
staging does not accept terms, authenticate an account, create a world or launch
the game. Use a legitimate account/session when running the full client; do not
commit session tokens, downloaded JARs, assets, worlds or user data to Git.

Official version metadata:
https://piston-meta.mojang.com/v1/packages/417a1afaf3fc8a3c35e573e9d3c76a90a7fc7330/1.20.4.json

The Linux selection has 52 libraries, including LWJGL 3.3.2 and its Linux native
JARs. The exact bundled GLFW is a 3.4.0 build at commit
`9a87635686c7fcb63ca63149c5b179b85a53a725`, reporting Wayland, X11, GLX and EGL.
Its native JAR SHA-256 is
`2a65e24cf41e120a66296c05092774d5864fbf8df05d6759085df2ce5c037794`.
This static/runtime identity inspection does not establish working native
window creation, input, rendering or Minecraft gameplay on XJ380.

`fetch --bootstrap-only` obtains JARs and the asset index for dependency work;
it deliberately does not claim complete assets. Normal `fetch` obtains every
asset object. `stage` checks the complete cache before installing files and
refuses missing/corrupt inputs. It installs a separate XJ380 shell/Java-source
launcher and explicitly labeled full-client and built-in Demo desktop entries.
The game and all upstream JARs remain unchanged. The optional
`IMAGE_MINECRAFT_CLIENT17=1` ext4 image profile stages the locked Java 17,
Xwayland, Mesa, LWJGL and libudev-zero, plus the XAudio playback adapter.
The launcher selects GLFW's Wayland/EGL path in a native Wayland session
and falls back to X11/GLX outside it. Use `MINECRAFT_CLIENT_BACKEND=x11` to
override that selection.

The full-client entry reads an owner-only, externally authenticated session
properties file. This profile does not implement Microsoft sign-in, verify
entitlement or mint credentials. Demo is the explicit upstream game mode and
does not test authenticated gameplay.
