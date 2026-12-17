# Local VS Code acceptance runtime

`libudev.so.1` is the existing reviewed libudev-zero 1.0.3 shared library used by
the local VS Code acceptance image. Its SHA-256 remains
`2b2553f14ec0534881a3d0cd3ace0bd354f808f336fc3be165080e978718361b`.

The source is libudev-zero commit
`ee32ac5f6494047b9ece26e7a5920650cdf46655`, under the adjacent ISC `LICENSE`.
The source archive and individual source file hashes, compiler flags and
`LIBUDEV_183` version script remain recorded in
`tools/vscode_graphics_runtime.lock.json`. The original artifact contains the
GCC 11.4.0 Ubuntu 22.04 CRT identification; its compiler and linker versions
were not recorded in the original lock.

Normal staging verifies the reviewed source inputs and installs these exact
locked binary bytes instead of rebuilding them with the host toolchain.
Different compiler, CRT or linker versions can produce a different binary
from the same source. A missing or changed artifact is an error, and is never
silently rebuilt or accepted under a new hash.

The library stays dynamically replaceable in Linux user space. It is staged
only for the explicitly requested local VS Code acceptance image, and is not
linked into the native kernel or proprietary applications. Ordinary release
image staging does not copy this directory. The staging tool retains the
upstream ISC license and complete runtime lock in the acceptance image.
