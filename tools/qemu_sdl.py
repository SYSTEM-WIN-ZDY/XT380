# SPDX-License-Identifier: Apache-2.0
"""Host-side SDL defaults for the two Minecraft KVM launchers."""
import os
from pathlib import Path


WSL_GPU = Path("/dev/dxg")
WSL_NVIDIA = Path("/usr/lib/wsl/lib/libnvidia-ml.so.1")


def display_options() -> str:
    # On WSLg, locking the pointer can stop physical motion entirely. With
    # show-cursor, QEMU uses the deltas of ordinary SDL window events for
    # the guest's relative PS/2 mouse, without enabling SDL relative mode.
    return "sdl,gl=core,show-cursor=on" if WSL_GPU.exists() else "sdl,gl=core"


def _wayland_socket(env: dict[str, str]) -> bool:
    name = env.get("WAYLAND_DISPLAY")
    if not name:
        return False
    path = Path(name)
    if not path.is_absolute():
        runtime = env.get("XDG_RUNTIME_DIR")
        if not runtime:
            return False
        path = Path(runtime) / path
    return path.is_socket()


def display_environment() -> dict[str, str]:
    env = os.environ.copy()
    wsl_gpu = WSL_GPU.exists()
    # WSLg's D3D12/EGL teardown can hang after QEMU has closed the guest
    # disk. Prefer X11/GLX and keep window motion independent of the backend.
    if env.get("DISPLAY"):
        env.setdefault("SDL_VIDEODRIVER", "x11")
    elif wsl_gpu and _wayland_socket(env):
        env.setdefault("SDL_VIDEODRIVER", "wayland")
    if wsl_gpu and env.get("SDL_VIDEODRIVER"):
        if env["SDL_VIDEODRIVER"] == "x11":
            env.setdefault("SDL_VIDEO_X11_FORCE_EGL", "0")
        env.setdefault("SDL_MOUSE_RELATIVE_MODE_WARP", "0")
        # WSLg can pick llvmpipe even with an explicit D3D12 adapter name.
        software = env.get("LIBGL_ALWAYS_SOFTWARE", "").lower() in ("1", "yes", "true", "on")
        if not software and not env.get("MESA_LOADER_DRIVER_OVERRIDE"):
            env.setdefault("GALLIUM_DRIVER", "d3d12")
            # WSLg can default to the integrated GPU on hybrid laptops. Use
            # the adapter from the HMCL play test when its WSL driver exists.
            if env["GALLIUM_DRIVER"] == "d3d12" and WSL_NVIDIA.is_file():
                env.setdefault("MESA_D3D12_DEFAULT_ADAPTER_NAME", "NVIDIA")
    return env
