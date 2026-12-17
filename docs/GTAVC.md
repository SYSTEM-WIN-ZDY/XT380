# 在 XJ380 桌面运行 Vice City

`gtavc.img` 是本地专用的 Ninja 目标。它把 Linux x86-64 版 reVC 作为独立用户程序放入 ext4 镜像，
通过 XJ380 的 Linux 兼容层、Xwayland 和 GLX 在原生桌面开窗。普通 `all`、`vdisk`、`complete`、
USB 和安装器目标不会收录游戏。无需安装 Minecraft 或 JDK。

## 准备引擎和原版数据

仅使用自己获授权的经典 PC 版安装目录。仓库不提供原版数据。保留引擎和各依赖的许可声明，
不要将原版素材、引擎包或含游戏的镜像随系统发布。镜像内的许可文本和构建清单位于
`/system/licenses/gtavc/`，不代表获得了再分发授权。

在已初始化子模块的 XJ380 工作树根目录执行。除系统构建工具外，宿主需要 Git、CMake、GNU Make、
C/C++ 编译器、Clang、pkg-config、dpkg-deb 和 zstd。验证时使用 CMake 3.31.10。按实际安装位置修改 `GTAVC_ROOT`，WSL 使用
`/mnt/<盘符>/...` 形式。游戏根目录、引擎缓存、镜像和测试目录都用 Git 工作树外的绝对路径，
不要经过符号链接。镜像与缓存应放在游戏目录之外。

```bash
export GTAVC_ROOT="$HOME/Games/Grand Theft Auto Vice City"
export GTAVC_CACHE="$HOME/.cache/xj380/gtavc"
vcdir="$HOME/.local/share/xj380/gtavc"
mkdir -p -m 700 "$vcdir"
export GTAVC_IMAGE="$vcdir/base.img"

python3 tools/terminal_runtime.py fetch
python3 tools/x11_runtime.py fetch
python3 tools/x11_glx_runtime.py fetch
python3 tools/gtavc_engine.py fetch
# 可选，用绝对路径指定另一套 CMake
# export CMAKE=/opt/cmake/bin/cmake
python3 tools/gtavc_engine.py build -j 6
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja gtavc.img
```

`fetch` 联网准备依赖。引擎固定为 reVC `a26fff4af555a8a425ac9f17d1dd718d00d1f942` 和
librw `0ad67ee226ea51beb3f465cb8857195e4db16029`。构建脚本在外部缓存中导出并适配源码。
引擎来自 [reVC](https://github.com/mrxenginner/reVC)，引擎和 librw 均以独立源码签出。
[依赖锁文件](../tools/gtavc_deps.lock.json) 记录 GLFW `3.4-4`、OpenAL Soft `1:1.25.1-2`、
mpg123 `1.33.3-2` 等包的版本与 SHA-256。

只有打包阶段读取 `GTAVC_ROOT`。脚本把选定资源直接复制到 `/var/tmp` 下新建的私有临时根，
统一为小写路径，仅在客体副本上应用 reVC 配套文件。Windows 程序、个人 MP3 目录和存档均不导入。
旧的纹理和显卡能力缓存也会跳过。引擎从原版归档按需读取纹理，避免首次运行时从 VirGL
读回全部纹理并生成与特定显卡绑定的归档。临时根在命令成功或报错后清理。
镜像验证成功后会替换
`GTAVC_IMAGE`，请为游玩另留测试盘。

## 可见窗口与存档

宿主需要支持 SDL2、OpenGL 和 VirGL 的 QEMU、仓库的 `OVMF.fd` 及可用的 X11 显示。
启动器默认使用 KVM、4 GiB 内存、PulseAudio 和临时磁盘快照，关闭虚拟机后丢弃快照中的写入。
每次启动的 `--work` 应是尚不存在的短目录名，父目录需已存在。以下示例沿用上面的环境变量。

```bash
python3 tools/run_gtavc.py start --work "$vcdir/window-1"
```

首次登录 XJ380 后双击桌面 **GTAVC** 图标，核对 linux-gui 请求的路径为 `/apps/gtavc.desktop` 后批准。
若使用已有账户或已删除图标，可按 Win+R 输入 `/apps/gtavc.desktop`。桌面模板只在首次初始化时复制。
入口调用 `/usr/bin/gtavc`，游戏目录为 `/opt/gtavc`。首次启动默认使用 800×600 窗口。
点击窗口使其取得输入焦点，用方向键和回车依次选择 **Start Game** 和 **New Game**。
空格可以跳过片头，按 Esc 暂停或退出。初始化 GL 和首次索引音频可能需要几十秒。
低负载初始设置保留限帧，关闭垂直同步和双遍透明度测试，视距设为 0.9。可以在游戏菜单中调整。
客体用户的存档与音频缓存写入 `$HOME/.gtavc/`，设置写入 `$HOME/.reVC.ini`。

要跨重启保留进度，先正常关闭虚拟机，再从基础镜像创建独立副本。使用 `--persist` 可直接写入这份副本。
可自行创建用户并双击桌面图标。下面示例中的可选参数 `--auto` 会输入随机生成的本地测试账号信息，
登录后通过 Win+R 打开同一入口。保管好首次启动目录里的 `credentials.json`，不要提交或分享。

```bash
cp --reflink=auto --no-clobber "$vcdir/base.img" "$vcdir/play.img"
export GTAVC_IMAGE="$vcdir/play.img"
python3 tools/run_gtavc.py start --work "$vcdir/play-1" --persist --auto
```

在游戏内保存并从客体正常关机，确认 QEMU 退出后再使用同一测试盘。

```bash
python3 tools/run_gtavc.py start --work "$vcdir/play-2" --persist --auto \
    --credentials "$vcdir/play-1/credentials.json"
```

## 离屏检查

以下命令从干净基础镜像启动临时快照，使用宿主 `cc` 编译 SDL 截图辅助库。启动脚本返回后虚拟机继续运行。
先检查 `launch-*.png` 中的提示，再按需操作。每张截图使用新名称。

```bash
export GTAVC_IMAGE="$vcdir/base.img"
work="$vcdir/check-1"
python3 tools/run_gtavc.py start --work "$work" --offscreen --audio wav --auto
python3 tools/run_gtavc.py control --work "$work" status
python3 tools/run_gtavc.py control --work "$work" screenshot desktop-check
```

工作目录中的 `session.json` 记录宿主渲染器，`qemu.log` 和 `serial.log` 用于排查启动问题，
`hda.wav` 保存音频输出。WSL 可用 `--adapter NVIDIA` 等名称片段指定 D3D12 适配器。
无 KVM 时可显式加 `--tcg`，软件渲染对照使用 `--software`。结束时优先从客体正常关机，
也可用 `control --work "$work" powerdown` 请求关机。`quit` 会直接停止 QEMU，可能丢失未写完的数据。

## 验证与排查

- 在 XJ380 客体中检查 `$HOME/.xj380-linux-gui/application-*.log` 的 `OpenGL renderer`、
  `OpenGL version` 与 `GS_PLAYING_GAME`。宿主的显卡预检只能确认宿主 SDL 选择了哪块显卡。
- 串口中的 `WAYLAND_GPU_FRAME` 和游戏退出时的 `WAYLAND_WINDOW_FRAMES` 可核对窗口提交路径。
  客体退出日志应包含 `Process reVC exit with code 0`。
- 音频经 OpenAL Soft、进程内 OSS 适配器和 XAudio 到达 HDA。高负载下可能出现短暂断音。
  若串口报告 DMA 超时，适配器确认旧流进入错误状态后会重开并重试一次。对照后续的
  `audio: starting shared`、应用日志和非静音采样，确认声音已经恢复。
- 合成回归无需原版安装目录或运行中的虚拟机。在工作树根目录运行
  `python3 -B -m unittest discover -s tests -p 'test_*gtavc*.py'`，
  再运行 `python3 -B tests/test_shortcuts.py` 与 `python3 -B tests/test_desktop_clicks.py`。
