# 在 XJ380 桌面运行 Linux QQ

独立测试盘使用[腾讯发布的 Linux QQ](https://im.qq.com/linuxqq/index.shtml) 3.2.36-55173（amd64）。
QQ 在 XJ380 的 Linux 兼容层中运行。普通系统盘、安装盘和发布镜像保持原样。

## 启动

在已准备好子模块和常规编译环境的仓库根目录执行以下命令。打包需要
`dpkg-deb`、`zstd`、`sgdisk`、`mtools`、`dosfstools`、`e2fsprogs` 和 GTK 3 开发头文件
（Debian/Ubuntu 上的 `libgtk-3-dev` 和 `pkg-config`），运行需要 QEMU 和 OVMF。

```sh
python3 tools/gen_ninja.py --out build.ninja &&
./ninja qq-fetch &&
./ninja qq -j8
```

`qq-fetch` 下载并校验缺少的安装包和运行库。若出现 `missing or damaged graphics runtime package`，
请在仓库根目录重新执行 `./ninja qq-fetch && ./ninja qq -j8`。QQ 与其他 Linux 桌面应用共享
`out/vscode/cache/runtime`，无需安装 VS Code。下载指定的 Void 软件包时，若镜像返回 404 或连接超时，
下载器会在备用镜像上重试同一文件。只有 SHA-256 与锁文件一致才会写入缓存。
缓存已备齐时可直接执行 `./ninja qq -j8`。
只打包可运行 `./ninja qq-image -j8`。默认镜像为 `out/qq/XJ380-qq.img`，新盘的 ext4 根分区为 2 GiB。
在 WSL 中将镜像放在 Linux 文件系统上可减少跨文件系统读取的开销。例如在首次打包前设定路径，
后续也使用同一路径启动。

```sh
QQ_IMAGE="$HOME/.local/share/xj380/qq-XSK2.1-new.img" ./ninja qq -j8
```

1. 首次启动时在 XJ380 内创建用户并登录，双击桌面的 **QQ**。也可在文件管理器打开 `/apps/QQ.desktop`。
2. 如收到文件访问提示，确认申请方为 `linux-gui`、路径为 `/apps/QQ.desktop` 后允许读取。
3. 等待扫码登录页，也可点击下方的“账号登录”。使用者自行决定是否登录。建议用测试账号验证。
4. 在搜索框或聊天编辑框中，单按 Shift 切换中英文。输入 `nihao` 后，用空格或数字选词。
   可在发送前清空草稿。旧盘不包含新增的 [GTK 输入法模块](INPUT_METHOD.md#linux-图形程序)，
   首次使用此版本请指定一个新的 `QQ_IMAGE` 路径。

系统默认给虚拟机分配 4 个虚拟 CPU、7168 MiB 内存，优先使用 KVM，无法使用时回退到 TCG。
目前内核只为 x87 和 SSE 保存上下文，详见 [浮点上下文测试](FPU_CONTEXT.md)。
QQ 测试机启动时会从虚拟 CPU 的功能列表中移除 AVX、AVX2、FMA、F16C 等扩展，
避免仅检查 CPUID 的库选择需要 YMM 或 ZMM 状态的指令。内核的 `/proc/cpuinfo` 也不再报告
这些能力。这项兼容性修正保留 KVM 加速和 SSE，不需要修改 QQ 安装包。

`QQ_NETWORK=user` 使用 e1000 和 QEMU 用户网络，无主机端口转发。可用 `QQ_NETWORK=none ./ninja qq`
检查断网提示。QQ 测试机默认使用 NVMe，以减少连续小写入时轮询虚拟磁盘寄存器的开销。
设置 `QQ_DISK_BUS=ahci` 可以切回原来的接口。两种接口使用相同的原始磁盘格式和
`cache=writeback`，保留来宾刷盘请求。可选变量还有 `QQ_ACCEL=auto|kvm|tcg`、`QQ_CPUS`、
`QQ_MEMORY_MIB`、`QQ_DISPLAY` 和 `QQ_QEMU`。

同一构建会复用已有盘，用户配置保存在来宾的个人目录中。镜像旁的 `.qq.json` 记录打包输入和关键组件哈希。
如组件已经变化或旧盘缺少匹配记录，使用新路径，例如 `QQ_IMAGE=out/qq/second.img ./ninja qq`。
请在清理 `out/` 前备份需要保留的镜像和记录。禁止将独立盘指向根目录的 `XJ380.img`。

## 兼容性与验证范围

- `linux-gui.elf` 启动原包的 `/opt/QQ/qq`。桌面入口使用 `--ozone-platform=x11`，经 Xwayland
  显示在 XJ380 桌面上，保留软件渲染和 Electron 默认沙箱设置。直接使用 Wayland 时曾复现首次启动无窗。
- 该程序最后一个 `PT_LOAD` 的相对地址为 `0x43da3000`。Linux ELF 加载器按段映射实际使用的页面，
  按页合并重叠权限，留出中间空隙，使解释器可映射到 `0x60000000`。每个映像的实际映射仍限 1 GiB。
  `fork` 共享只读代码和常量页，可写数据保持私有。若 `mprotect` 申请写权限，先分离对应的共享页。
  这能降低登录后 Chromium 创建聊天窗口渲染进程时的内存峰值。
- `tools/qq_runtime.lock.json` 固定原包及三项额外动态库的来源和 SHA-256。只提取包文件，不执行安装脚本。
  QQ 和图标留在本机缓存、测试盘内。镜像中可查看 `/system/licenses/qq-acceptance/MANIFEST.json`、
  各库的版权文件及 `/opt/QQ/LICENSE*`。此集成仅供本地兼容性验证。
- 自动回归验证扫码页与账号登录页，登录后的聊天列表需使用者扫码确认。语音和直播插件仍缺 PulseAudio、
  OpenGL 等依赖。虚拟机的本地账户、登录信息和缓存会随镜像保留，请妥善保管。

## 回归测试

使用未登录过的独立镜像。以下测试在每轮的新副本中设置临时系统用户，只双击一次桌面快捷方式。
联网模式检查扫码图案是否加载，随后切换到账号登录页，不输入 QQ 账号或密码。每次运行应选择新的输出目录。
测试从首次启动 QQ 起检查来宾中所有未处理的 Linux 异常，包含只带工作线程名或进程号的故障。
即使等待窗口超时，测试也会复查串口。单凭线程名无法确定发生异常的程序。

```sh
PYTHONPATH=.:tests python3 -m unittest test_qq_runtime test_qq_qemu test_elf_loader test_epf_pages test_page_directory_lifetime
export QQ_IMAGE=out/qq/clean-test.img
./ninja qq-image -j8
python3 tests/run_qq_qemu.py --output out/qq/test-offline
python3 tests/run_qq_qemu.py --online --runs 5 --output out/qq/test-online
```

`result.json` 记录各轮从双击到首次识别登录面板、显示扫码图案、切换到稳定账号页的耗时和失败原因。
任何一轮超时、物理页分配失败或 QQ 进程异常都会使测试返回非零。串口中若出现 `[frame-failure]`
并且 `free=0/0/0`，表示来宾已耗尽可分配物理页，可能导致新渲染进程创建失败和白窗。
启动诊断可查看各轮的 `serial.log`、`qq-account.png` 或 `qq-offline.png`。手动启动时，
串口日志位于镜像旁，应用输出位于来宾个人目录的 `.xj380-linux-gui/application-<PID>.log`。

以下可选联网测试在未登录镜像的临时副本上启动真实 QQ，切换至空白账号框后，
分别用空格和数字 1 选词，核对“你好”和“你好你好”的字形。测试从发出选词键计时，
要求两次都在 3 秒内上屏，`selection_ms` 包含测试器按键后的等待。测试不会提交登录。
字形校验使用当前版本在 1280×768 桌面上的固定布局，升级客户端或字体时需重新核对。

```sh
python3 tests/run_linux_ime_qemu.py --backend=qq-online --output out/qq/test-ime-qq
```

### 测量启动和输入延迟

使用未登录过的独立镜像。每轮都会在新副本上启动 QQ，等待扫码页，切换到账号页，
在空白账号框中输入六个 `w` 后逐个退格。测试不会提交登录，也不会在结果目录保留截图。

```sh
python3 tests/run_qq_perf_qemu.py --online --image "$QQ_IMAGE" --output out/qq/test-qq-perf --runs 3
```

`result.json` 分别记录双击、读取桌面文件的授权操作、检测到 QQ 进程、识别扫码页和切换到账号页的时间。
每次按键从 QEMU 接收按键指令计至首次检测到字形变化，包含画面采样开销。磁盘统计取各阶段
QEMU 系统盘的计数差值，包括同一来宾中其他程序的 I/O。部分 QEMU 版本对 NVMe 报告的
`flush_operations` 为零，不能用这个计数判断来宾是否发出刷盘请求。比较版本时应保持加速器、
内存、磁盘总线、网络和 CPU 数量一致。切换面板或任一按键耗时达到 3 秒即失败。
`worst_interaction_ms` 包含切换和按键，不计首次启动。

可用 `--writers 1` 到 `--writers 4` 同时测试真实 QQ 和后台写入。仅在临时副本里，
测试用户的快捷方式会先启动无窗口辅助程序，再按安装包桌面入口的参数运行 QQ。
每个后台进程在启动 8 秒后开始覆盖自己的 256 字节文件，每次写入后休眠 1 毫秒，
最多写入 30,000 次。这个模式还会测试两次拼音选词，并将选词延迟计入最慢交互。
辅助程序在启动后台进程前检查来宾的 CPUID 和 `/proc/cpuinfo`。缺少 SSE2 或报告了
当前内核没有启用的 AVX 系列能力会导致测试失败。

```sh
python3 tests/run_qq_perf_qemu.py --online --image "$QQ_IMAGE" --output out/qq/test-loaded-qq \
  --writers 4 --runs 2
```

`writer_counts` 记录扫码页出现、账号框获得焦点、英文输入与删除完成、中文选词完成时
每个后台进程的写入进度。两次采样之间如有任一进程未推进，该轮失败。测试拒绝含有
系统账号注册文件或已有测试用户目录的镜像，运行时只输入固定测试文本，不提交登录。

### 持续写盘时测量交互

下列离线测试使用相同的虚拟机配置，在无账号镜像的临时副本中运行一个 960×640 的 GTK 3
测试窗口。四个线程持续覆盖各自的 256 字节文件。每次点击、按键和滚动后，前台完成 32 次
小写入再重绘。测试器从发出输入指令开始计时，直到画面上分散的五处采样点均变为目标颜色。
每次操作都必须小于 3 秒。结束后还会核对前台写入记录和各个后台线程的进度。
`result.json` 中的 `blockstats` 按操作和轮次记录整个系统盘的计数变化，和 `samples_seconds`
一一对应。读取计数的时间不计入交互延迟。

```sh
python3 tests/run_qq_interaction_qemu.py --image "$QQ_IMAGE" --output out/qq/test-io-latency \
  --writers 4 --burst 32 --rounds 5
```

也可在持续写入时分别测试读取与路径查找。以下测试仅在点击切换时增加读取或打开文件的操作，
按键和滚轮仍只写一次进度记录，作为同轮对照。

```sh
python3 tests/run_qq_interaction_qemu.py --image "$QQ_IMAGE" --output out/qq/test-page-reads \
  --writers 4 --reads 1536 --rounds 5
python3 tests/run_qq_interaction_qemu.py --image "$QQ_IMAGE" --output out/qq/test-path-lookups \
  --writers 4 --lookups 32 --rounds 3
```

每个面板各有 64 个不同的 4 KiB 合成数据页。`--reads 1536` 会走访选中面板的所有页 24 次，
每次用 `pread` 读取一页并校验页首和页尾。`--lookups 32` 会按路径打开并关闭同一个文件 32 次。
测试核对 `checked_pages` 和 `checked_paths` 的累计值。物理读取次数见 `blockstats`。为量出
超时幅度，测试器最多观察 60 秒，3 秒的通过门槛保持不变。

这个测试用于复现文件系统竞争。真实群聊还要加载聊天数据并等待网络。扫码后应另测初次打开群聊、
往返切换已有会话、滚动和中文选词，点击后以右侧显示对应消息为准。无需发送消息。

比较内核版本时，先完成构建和镜像复制，再逐轮运行。记录磁盘接口、同时运行的虚拟机数量和
宿主机是否在换页。即使中位数很低，任一操作达到 3 秒也算该轮失败。首次同步和再次打开
已有会话应分别记录，避免把左栏选中状态变化当成聊天内容已显示。

下面两组主机测试可单独定位调度和文件系统的开销。

```sh
PYTHONPATH=.:tests python3 -m unittest -v test_scheduler_fairness test_native_ext4_write
```

调度测试模拟一个线程运行 15 秒后阻塞，队列空闲，再唤醒两个竞争线程。对照组清除队列的
虚拟运行时间下限，分别检查远程唤醒、定时到期和新线程入队后的等待。ext4 测试在同一
inode 表块内放置大小不同的相邻文件，测量覆写 64 字节时的校验 CPU 时间，并检查事务次数、
刷盘次数和文件内容。两组测试都无法测出登录后群聊的实际显示时间。

QQ 的多个进程会反复读取同一大型模块。可写 ext4 根卷只缓存重复读取的完整 1 MiB 数据块。
可用内存充足时缓存上限为 128 MiB。检测到可用内存低于 1 GiB 时回收扩展的 64 MiB，
低于 512 MiB 或缓存空闲 30 秒后，在后续 I/O 检查时全部回收。写入前仍会使重叠的缓存失效。
