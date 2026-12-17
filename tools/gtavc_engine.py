#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build the optional Linux engine outside XJ380. No original PC files are needed here."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

if __package__:
    from .build_guard import require_unlocked
    from .gtavc_image import external_path
    from .terminal_runtime import digest
else:
    from build_guard import require_unlocked
    from gtavc_image import external_path
    from terminal_runtime import digest

ROOT = Path(__file__).resolve().parents[1]
REVC = "a26fff4af555a8a425ac9f17d1dd718d00d1f942"
LIBRW = "0ad67ee226ea51beb3f465cb8857195e4db16029"
LIBS = ("libglfw.so.3", "libopenal.so.1", "libmpg123.so.0")


def cache_dir() -> Path:
    default = Path.home() / ".cache/xj380/gtavc"
    cache = external_path("GTAVC_CACHE", Path(os.environ.get("GTAVC_CACHE", default)))
    if "GTAVC_ROOT" in os.environ:
        game = external_path("GTAVC_ROOT", Path(os.environ["GTAVC_ROOT"]))
        if cache.is_relative_to(game) or game.is_relative_to(cache):
            raise ValueError("keep GTAVC_CACHE separate from GTAVC_ROOT")
    return cache


def git(source, *args):
    return subprocess.check_output(["git", "-C", str(source), *args], text=True).strip()


def fetch(cache: Path) -> None:
    """Only this explicit command needs network access. Never reset a local checkout."""
    cache.mkdir(mode=0o700, parents=True, exist_ok=True)
    source = cache / "engine"
    if not (source / ".git").is_dir():
        git(cache, "init", "engine")
    if not (source / "CMakeLists.txt").is_file():
        git(source, "fetch", "--depth=1", "https://github.com/mrxenginner/reVC.git", REVC)
        git(source, "checkout", "--detach", REVC)
    if git(source, "rev-parse", "HEAD") != REVC:
        raise ValueError("unexpected reVC checkout, select an empty GTAVC_CACHE")
    git(source, "submodule", "update", "--init", "--depth=1", "--", "vendor/librw")
    subprocess.run([sys.executable, str(ROOT / "tools/gtavc_deps.py"), "fetch",
                    "--cache", str(cache / "deps")], check=True)


def edit(path: Path, before: str, after: str) -> None:
    text = path.read_text()
    if text.count(before) != 1:
        raise ValueError(f"unexpected engine source in {path.name}")
    path.write_text(text.replace(before, after))


def adapt(source: Path) -> None:
    # The original Linux port writes to its working directory. The desktop launcher
    # supplies a short absolute per-user path while the resource directory stays read-only.
    glfw = source / "src/skel/glfw/glfw.cpp"
    edit(glfw, 'strcpy(szUserFiles, "userfiles");',
         'snprintf(szUserFiles, sizeof(szUserFiles), "%s", getenv("GTAVC_USER"));')
    edit(glfw, 'main(int argc, char *argv[])\n{', '''main(int argc, char *argv[])
{
    const char *user = getenv("GTAVC_USER");
    if (!user || user[0] != '/' || strlen(user) > 180 ||
        (mkdir(user, 0700) != 0 && errno != EEXIST) || access(user, W_OK | X_OK) != 0) {
        fprintf(stderr, "Cannot open the Vice City user directory. Use the desktop launcher.\\n");
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);''')
    edit(source / "src/core/re3.cpp", 'mINI::INIFile ini("reVC.ini");',
         'mINI::INIFile ini(getenv("GTAVC_INI") ? getenv("GTAVC_INI") : "reVC.ini");')
    # Xwayland often only advertises the desktop resolution. Respect the saved
    # client size even when that size is unavailable as a fullscreen mode.
    edit(glfw, '(!FrontEndMenuManager.m_nPrefsWindowed || (vm.flags & rwVIDEOMODEEXCLUSIVE))',
         '!FrontEndMenuManager.m_nPrefsWindowed')
    # Linux statvfs on a regular file is unavailable in the compatibility layer.
    # The only consumer is alignment for a temporary buffer. Use the image's
    # reported I/O block size, keeping normal buffered reads and permission checks.
    cd = source / "src/core/CdStream_posix.cpp"
    edit(cd, 'if((statvfs("models/gta3.img", &fsInfo)) < 0)', '''struct stat image = {};
    int rc = stat("models/gta3.img", &image);
    fsInfo.f_bsize = image.st_blksize > 0 ? image.st_blksize : CDSTREAM_SECTOR_SIZE;
    if (rc < 0)''')
    edit(cd, "O_RDONLY | O_NOATIME", "O_RDONLY")

    # Stream textures from the original archive using reVC's on-demand path.
    # The optional hardware-specific cache writes hundreds of MiB into models/
    # and requires per-texture GPU readbacks on VirGL.
    edit(source / "src/core/config.h", "#define USE_TXD_CDIMAGE\t\t", "// #define USE_TXD_CDIMAGE\t\t")

    # Keep actual errors and state transitions. Per-stream DEV logging otherwise
    # issues thousands of tiny synchronous writes on a fresh installation.
    edit(source / "src/core/common.h", "#if 0\n#define DEV(f, ...)", "#if 1\n#define DEV(f, ...)")

    # OpenAL Soft probes /dev/dsp with stat during enumeration. The process-local
    # XAudio bridge implements open directly, so try the default device once.
    device = source / "src/audio/oal/aldlist.cpp"
    marker = 'defaultDeviceName = (char *)alcGetString(NULL, ALC_DEFAULT_ALL_DEVICES_SPECIFIER);'
    edit(device, marker, marker + r'''
        static char fallback[] = "OpenAL Soft\0";
        if (!devices || !*devices) devices = fallback;
        if (!defaultDeviceName || !*defaultDeviceName) defaultDeviceName = devices;''')

    # The PC data set uses one lowercase audio directory. Skip console path
    # probes and repeated case-insensitive scans across 1,219 stream names.
    edit(source / "src/core/config.h", "#define PS2_AUDIO_PATHS ", "// #define PS2_AUDIO_PATHS ")
    stream = source / "src/audio/oal/stream.cpp"
    edit(stream, "char *real = casepath(filename);", r'''char *real = nullptr;
    if (strncasecmp(filename, "audio\\", 6) == 0 && strlen(filename) < sizeof(m_aFilename)) {
        real = strdup(filename);
        if (!real) return false;
        for (char *p = real; *p; ++p) {
            if (*p == '\\') *p = '/';
            else if (*p >= 'A' && *p <= 'Z') *p += 'a' - 'A';
        }
    } else {
        real = casepath(filename);
    }''')
    audio = source / "src/audio/sampman_oal.cpp"
    edit(audio, r'FILE *cacheFile = fcaseopen("audio\\sound.cache", "rb");', '''
    char userCache[256];
    snprintf(userCache, sizeof(userCache), "%s/sound.cache", getenv("GTAVC_USER"));
    FILE *cacheFile = fopen(userCache, "rb");''')
    edit(audio, r'cacheFile = fcaseopen("audio\\sound.cache", "wb");', 'cacheFile = fopen(userCache, "wb");')

    gl = source / "vendor/librw/src/gl/gl3device.cpp"
    edit(gl, 'if(!glfwInit()){', '''glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
    glfwSetErrorCallback([](int code, const char *description) {
        fprintf(stderr, "GLFW %d: %s\\n", code, description);
    });
    if(!glfwInit()){''')
    edit(gl, 'glGlobals.monitor = glfwGetMonitors(&glGlobals.numMonitors)[0];',
         '''GLFWmonitor **monitors = glfwGetMonitors(&glGlobals.numMonitors);
    if (!monitors || glGlobals.numMonitors < 1) {
        glfwTerminate();
        return 0;
    }
    glGlobals.monitor = monitors[0];''')
    marker = 'glfwDestroyWindow(win);\n\t\treturn 0;\n\t}\n\n\tprintf("OpenGL version:'
    edit(gl, marker, marker.replace('printf("OpenGL version:',
                                    'printf("OpenGL renderer: %s\\n", glGetString(GL_RENDERER));\n\tprintf("OpenGL version:'))


def source_tree(cache: Path, source: Path) -> Path:
    checkout = cache / "engine"
    # Export only tracked trees at the pinned revisions. No local build scripts,
    # untracked overlays or user changes from an existing checkout are consumed.
    source.mkdir(mode=0o700)
    for path, revision in ((".", REVC), ("vendor/librw", LIBRW)):
        if git(checkout / path, "rev-parse", "HEAD") != revision:
            raise ValueError(f"unexpected {path} revision")
        (source / path).mkdir(parents=True, exist_ok=True)
        with subprocess.Popen(["git", "-C", str(checkout / path), "archive", revision],
                              stdout=subprocess.PIPE) as archive:
            subprocess.run(["tar", "-xf", "-", "-C", str(source / path)], stdin=archive.stdout, check=True)
            if archive.wait():
                raise ValueError("engine source export failed")
    adapt(source)
    return source


def build(cache: Path, jobs: int) -> None:
    sysroot = cache / "sysroot"
    subprocess.run([sys.executable, str(ROOT / "tools/gtavc_deps.py"), "extract",
                    "--cache", str(cache / "deps"), "--root", str(sysroot)], check=True)
    cmake = os.environ.get("CMAKE", "cmake")
    prefix = sysroot / "usr"
    env = dict(os.environ, PKG_CONFIG_SYSROOT_DIR=str(sysroot),
               PKG_CONFIG_LIBDIR=str(prefix / "lib/x86_64-linux-gnu/pkgconfig"))
    with tempfile.TemporaryDirectory(dir=cache, prefix="export-") as temporary:
        source = source_tree(cache, Path(temporary) / "src")
        build_dir = Path(temporary) / "build"
        subprocess.run([cmake, "-S", str(source), "-B", str(build_dir), "-G", "Unix Makefiles",
                        f"-DCMAKE_PREFIX_PATH={prefix}", "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_SKIP_RPATH=ON",
                        "-DREVC_AUDIO=OAL", "-DLIBRW_PLATFORM=GL3", "-DLIBRW_GL3_GFXLIB=GLFW",
                        "-DREVC_WITH_LIBSNDFILE=OFF", "-DREVC_WITH_OPUS=OFF",
                        f'-DCMAKE_CXX_FLAGS=-DUSE_UNNAMED_SEM -fno-strict-aliasing '
                        f'-ffile-prefix-map="{source}"=reVC -I"{prefix}/include" -I"{prefix}/include/x86_64-linux-gnu"'],
                       env=env, check=True)
        subprocess.run([cmake, "--build", str(build_dir), "--target", "reVC", "-j", str(jobs)], env=env, check=True)
        bundle = Path(temporary) / "bundle"
        bundle.mkdir()
        shutil.copy2(build_dir / "src/reVC", bundle / "reVC")
        shutil.copytree(source / "gamefiles", bundle / "gamefiles")
        shutil.copy2(source / "res/images/logo_1024.png", bundle / "gamefiles/gtavc.png")
        shutil.copy2(source / "LICENSE.md", bundle / "reVC.LICENSE")
        shutil.copy2(source / "vendor/librw/LICENSE", bundle / "librw.LICENSE")
        notice = (source / "src/audio/oal/aldlist.cpp").read_text().split("*/", 1)[0]
        (bundle / "licenses").mkdir()
        (bundle / "licenses/Creative-Labs.txt").write_text(notice + "*/\n")
        shutil.copytree(sysroot / "runtime/licenses", bundle / "licenses", dirs_exist_ok=True)
        (bundle / "lib").mkdir()
        for name in LIBS:
            shutil.copyfile(sysroot / "runtime/lib" / name, bundle / "lib" / name)
        files = {p.relative_to(bundle).as_posix(): digest(p) for p in sorted(bundle.rglob("*")) if p.is_file()}
        metadata = {"revc": REVC, "librw": LIBRW, "files": files}
        (bundle / "manifest.json").write_text(json.dumps(metadata, sort_keys=True, indent=2) + "\n")
        target = cache / "bundles" / digest(bundle / "manifest.json")
        target.parent.mkdir(exist_ok=True)
        if not target.exists():
            bundle.rename(target)
        current = Path(temporary) / "current"
        current.write_text(target.name + "\n")
        current.replace(cache / "current")


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["fetch", "build"])
    parser.add_argument("-j", type=int, default=6)
    args = parser.parse_args()
    cache = cache_dir()
    if args.action == "fetch":
        fetch(cache)
    else:
        build(cache, args.j)


if __name__ == "__main__":
    main()
