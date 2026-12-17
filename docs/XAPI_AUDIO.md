# XAudio V1

XAudio 是 XAPI 的 PCM 音频流接口，头文件为 `xaudio.h`；用户态文件播放器使用
`xaudio_player.h`。两者已由 `xapi.h` 引入。系统调用入口为 `XAPI_AUDIO`（7495）。

## 实现范围

- 一个共享输出端点（ID 1，ID 0 表示默认设备），后端支持 HDA、Intel ICH AC’97、ES1371 和 SB16。
- 独立的进程所属音频流、并发混音、每流音量/静音和授权的设备主音量/静音。
- 交错 S16_LE，单声道或双声道（L/R），8000、11025、16000、22050、24000、32000、44100、48000 Hz。
- 内核使用整数线性插值重采样到设备原生速率（SB16 为 44100 Hz，其余为 48000 Hz）、双声道；宽整数混音后饱和转换。
- 用户态异步播放器支持整数 PCM WAV（8/16/24/32 位）及 MP3，按块读取和解码。

首版不提供录音端点；打开输入流或调用 Read 返回 `-EOPNOTSUPP`。设备热插拔、
自动切换、共享内存传输、poll 描述符和持久配置加载留待后续实现。主音量是运行时
设置，不会自动读写 `/config`；后续持久化应使用 `/config/audio/`，个人偏好放在用户目录。

驱动型号、虚拟机配置及播放验证见 [音频驱动说明](AUDIO_DRIVERS.md)。
主工程 QEMU 启动现在默认自动检测宿主输出后端，优先尝试可连接的 PulseAudio；下文 SDL
缓冲调优和播放验证记录保留其当时的配置。当前选择顺序、手动覆盖和检测范围见
[QEMU 宿主音频自动选择](AUDIO_DRIVERS.md#qemu-宿主音频自动选择)。

## PCM 流契约

所有描述符/输出结构先填写 `size = sizeof(...)` 和 `version = XAUDIO_ABI_VERSION`。
V1 严格检查结构大小；输入描述符的保留字段为零。公共结构不包含内核指针。

Enum 返回设备数量；Read/Write 返回传输帧数；其他操作成功返回 0，失败返回负 errno。
音频接口直接返回错误，不使用 POSIX 包装层的 `-1/errno` 转换。

一帧包含同一时刻所有声道的采样。双声道 S16 一帧是 4 字节。Write 允许部分写入，
单次最多接收 256 帧，应用必须按返回值推进地址。返回后可以复用已接收部分的缓冲区。
同一流的并发写入以发布顺序排列；需要确定数据顺序的应用应使用单个生产者。

`timeout_ms` 为 0 时立即操作，-1 时无限等待（可被信号中断），正数为等待上限。
没有空间时立即写返回 `-EAGAIN`，超时返回 `-ETIMEDOUT`。控制命令中止等待返回 `-EINTR`。
关闭后的新操作返回 `-EBADF`。Wait 也可能因错误事件立即成功返回，调用者必须检查 events。
当前等待以 1 ms 的调度睡眠检查条件，不忙轮询；调度延迟仍可能增大实际唤醒时间。

Open 创建 READY 流，允许预填。缓冲容量默认 4096 帧，可指定 256–8192 帧；唤醒阈值
默认 1 帧。内核当前预留 64 条流的固定存储，耗尽返回 `-ENOSPC`；此配额限制音频资源，
不限制应用实例或应用启动频率。Write 不隐式开始播放。

| 命令 | 行为 |
| --- | --- |
| START | READY/RUNNING → RUNNING；PAUSED 使用 RESUME。 |
| PAUSE | RUNNING → PAUSED，保留队列；重复暂停成功。 |
| RESUME | READY/PAUSED/RUNNING → RUNNING。 |
| STOP | 丢弃软件队列，重置重采样相位，回到 READY，并中断已在等待的写入/Wait。 |
| DRAIN | READY/RUNNING/PAUSED → DRAINING，继续播放剩余数据，期间写入返回 `-EBUSY`。 |
| Close | 撤销句柄并丢弃队列；已混入设备缓冲的数据仍可能播放。 |

DRAIN 完成后回到 READY，DRAINED 保持有效，直到 START、RESUME、STOP 或新增写入。
空流排空立即完成。暂停/停止/静音影响之后生成的混音块；公共 DMA 中已有的声音存在尾音。
DRAIN 根据 DMA 完成确认结束，覆盖最后不足一块的数据；不以估算时长睡眠代替播放进度。

`submitted_frames` 是接收量；`played_frames` 是硬件确认量，按本流采样率计数；
`dropped_frames` 是 STOP 丢弃量；`pending_frames` 包含软件队列及已进入混音/设备流水线的量。
这些计数从 Open 起累计，STOP 不清零。`submitted = played + dropped + pending`。
Query 返回状态快照、单调时间戳、延迟估计和进度精度说明。延迟估计包含软件队列及
整个硬件环的保守预算，不是声学测量值。`position_flags` 表明是块级硬件确认进度。

初始 HDA 后端使用八个 1024 帧周期（约 170.7 ms），优先承受调度抖动；具体值通过
GetDeviceInfo 查询。没有待播放的数据和仍在硬件中的有效帧时，后端停止 DMA；Open、预填、
暂停后的空闲及等待文件授权不会独自启动硬件。START/RESUME/DRAIN 有待播放数据时才启动一个新环。
应用欠载只影响该流，不停止其他流；实际生成静音的混音周期计入 underrun_count。
硬件环未能及时补入时，后端停止 DMA 并把当时的流置为 ERROR，不把可能重播的内容算作新播放。
错误句柄继续报错；应用关闭后重新 Open 可以启动新会话，无须因一次 DMA 失步重启整个系统。
重新初始化复用并清零 DMA 缓冲，重置进度和完成凭据，避免重播旧样本或重复累计旧帧。

HDA 进度以持续采样的 LPIB 字节位置为准，BCIS 完成通知允许重复或与位置读取交错。
其他后端分别采样 ICH CIV/PICB、ES1371 DAC2 frame count 和 SB16 DMA5 剩余字数。两次采样之间
间隔达到整圈时才存在无法辨别绕回的风险；两次整块完成之间的间隔不能代替采样间隔。
宿主音频暂停取数时，频繁采样仍可证明位置没有绕回，不增加播放计数；持续五秒没有任何字节
进展才作为独立的设备停滞错误。FIFO/描述符错误和未准备的周期仍立即使本次播放失败。

句柄绑定进程和执行映像。fork 子进程不能操作父进程句柄；成功 exec 和进程退出撤销资源。
关闭/重用槽位期间，进行中的用户拷贝必须重新检查句柄代际与 STOP 序号才能发布数据。
固定槽位存储保证并发关闭时没有待释放的 PCM 指针。中断只推进硬件进度，不操作动态队列；
混音、用户拷贝、分配和等待均在自旋锁外完成，锁内只进行有界的元数据和小块 PCM 操作。

## 音量和设备设置

`XAUDIO_VOLUME_ONE`（65536）为原音量，范围 0–65536，线性增益。SetMute 单独保存静音状态，
不改变音量数值。普通应用只能设置自己的流。GetDeviceSettings 可读主音量；
SetDeviceSettings 仅允许 Root、System、Admin，或具有 ChangeSettings 权限的 Custom 账户。
设备主音量在各流混合后应用，再做饱和转换。

## 使用顺序

```text
AudioOpen → Write 预填 → Control(START)
          → 按返回帧数循环 Write
          → Control(DRAIN) → Wait(DRAINED) 并检查返回事件 → Close
```

在 GUI 主线程使用立即写入，或让工作线程供数。Wait 的 WRITABLE 按唤醒阈值报告；
Write 可以接收低于阈值的剩余空间。流句柄不是文件描述符。

## 文件播放器

```text
AudioPlayerOpen(path, &player)
AudioPlayerPlay(player)
AudioPlayerQuery(player, &status)  // PLAYING → DRAINING → COMPLETED
AudioPlayerClose(player)
```

播放器使用私有用户态 clone 工作线程、独立栈和关闭时 join。Open 解析文件并创建 READY 流，
Play 开始供数，Pause 保存位置，Stop 回到起点。Seek 同步执行：清除旧软件队列、等待旧硬件尾音，
再建立新播放位置基准。MP3 跳转可能需要扫描文件。MP3 时长初始报告 DURATION_UNKNOWN；
WAV 时长可由头部得出。播放完结事件由底层流排空确定。Query.error 给出异步错误。

播放器使用 8192 帧的软件队列，每次唤醒连续处理部分写入，填满可写空间或达到有界批次后再
休眠。内核单次 Write 最多接收 256 帧；只写一次就休眠会把供数速率限制在调度唤醒频率上，
在较粗的时间片下无法持续播放 44.1/48 kHz 音频。批处理不改变每帧的偏移、部分写入和错误处理。

播放器当前每进程最多 16 个实例；继承到 fork 子进程的播放器句柄返回 -EBADF。为避免
使用多线程 fork 时复制的锁/分配器状态，子进程在 exec 前新建播放器返回 -EOPNOTSUPP。进程退出由内核
回收流、线程和文件表；正常 Close 会先等待工作线程完全退出，再释放解码器和栈。播放器不是
硬实时回调接口，也不会从内核调用应用函数。

## 构建和验证

```sh
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja all
python3 -m unittest discover -s tests -p 'test_audio*.py' -v
python3 -m unittest discover -s tests -p test_hda_audio.py -v
python3 tests/run_audio_qemu.py
python3 tests/run_audio_qemu.py --backend sdl --memory 8192 --no-fault --mp3-seconds 30
python3 tests/run_audio_gui_qemu.py --full-track --relaunch
SDL_AUDIODRIVER=pulseaudio python3 tests/run_audio_multitask_qemu.py
python3 tests/audio_latency_probe.py --self-test
python3 tests/gui_window_probe.py --self-test
python3 tests/audio_fault_capture.py --self-test
python3 -m unittest discover -s tests -p test_serial_overlay.py -v
python3 -m unittest discover -s tests -p test_scheduler_sleep_wake.py -v
python3 -m unittest discover -s tests -p test_apic_calibration.py -v
python3 -m unittest discover -s tests -p test_current_cpu_identity.py -v
python3 -m unittest discover -s tests -p test_idle_worker_wait.py -v
python3 -m unittest discover -s tests -p test_cpu_runtime_idle.py -v
python3 -m unittest discover -s tests -p 'test_scheduler_*.py' -v
python3 -m unittest discover -s tests -p test_ime_user_store.py -v
python3 -m unittest discover -s tests -p test_file_io_scope.py -v
python3 tests/probe_sdl_audio.py --seconds 300 --samples 2048 --output /tmp/sdl-audio.json
```

`out/audio-demo.elf` 被安装到 `/apps/audio-demo/audio-demo.elf`。它通过串口报告并发 PCM、
重采样、硬件帧计数和排空结果，并播放参数指定文件；未传参数时执行 PCM 检查，再尝试
`/xaudio-test.wav` 和 `/xaudio-test.mp3`。MP3 由镜像脚本从 `resources/星星点灯.mp3` 安装；
未安装的可选样本显示 SKIP，拒绝读取或其他错误判失败，不再将无读取权限当成样本缺失。
播放器通过独立的 XMP3 用户态接口解码 MP3；实现及许可证见 `docs/XAPI_MP3.md`。

## 2026-11-03 DMA 生命周期回归

用户日志记录 `audio: DMA progress stalled/lost (completed=1252 previous=1252)` 后，
旧后台直接退出，之后两次启动 demo 均为 `FAIL open stereo: -5`。该失败发生在打开文件和授权前。
主机专项新增空闲不启动 DMA、暂停/排空、故障句柄隔离、后续新流恢复，以及 HDA 初始化残留中断、
缓冲复用清零和启动失败重试检查。有效播放期间的整个硬件环失步检查继续保留。

`run_audio_qemu.py` 使用副本镜像和临时故障注入内核，先空闲 35 秒，再注入一次真实 HDA
进度调用失败。旧音频后台在之后两次启动都返回 -EIO，录音峰值为 0；修复后的后台让旧流报错，
随后 demo 的并发 PCM、硬件计数、排空、WAV 播放及线程回收全部通过，并播放正式 MP3 的一秒前缀、
停止、跳转并关闭，捕获峰值为 7000。该检查使用四核 QEMU 的 HDA/WAV 后端，未验证整首 MP3
或物理声卡；由宿主退出虚拟机，不宣称完成 guest 正常关机。

### 播放期间的 GUI 调度延迟

多窗口复现中，`CreateWindow` 的任务栏刷新在系统调用关闭中断的上下文中，重复读取、解码并缩放
所有窗口的图标。一次采样直接停在 PNG Huffman 解码，音频线程已超过唤醒时间；相邻记录中音频
服务间隔约 3.65 秒，远大于 170.7 ms 的硬件环预算。调度器的全局开关和各 CPU 嵌套深度均正常，
因此不能用限制应用实例数或增大音频缓冲掩盖这一问题。

GUI 调用现在在保存用户寄存器及私有 FPU 映像后允许中断；返回汇编在恢复用户状态和使用
每 CPU 暂存区之前再次关闭中断。窗口生命周期门保护允许抢占后的查找、绘制和删除；慢工作不持有
元数据自旋锁。任务栏刷新只发布失效，专用线程解码，图形线程绘制已经缓存的 64×64 像素。
缓存仍以调用者身份读取并检查文件权限，按文件实际内容匹配；不让内核后台代替调用者重新打开路径。
普通关闭和替换会释放图标引用；强杀恰好发生在准备图标的临时引用阶段时，仍可能保留缓存槽，
耗尽后新图标使用占位图。缓存有固定上限，此处不宣称已解决任意内核调用被强杀后的资源回收。

HDA 优先配置独立 MSI 路由，在完成或错误中断中唤醒音频线程；不支持 MSI 时明确回退到位置轮询。
中断路径不输出串口或执行全缓存刷新。AHCI 在超时边界重新检查完成和错误状态，避免把已经完成的
命令误报为永久端口故障；未完成或状态不明的 DMA 仍然报错。

实际多应用复测又在首个 xPhoton 的进程创建阶段观察到约 276 ms 的 HDA 采样间隔。
该路径仍在创建锁内关闭中断，连续进行 TCB/内核栈/用户栈准备和串口输出；ELF 加载也曾在
借用子进程 CR3 时禁止抢占。应用启动入口需要与 GUI 一样允许抢占，线程创建使用锁外准备、
短事务发布，ELF 内容通过明确的目标页表及物理映射写入，避免抢占恢复到父 CR3 后写错地址空间。

`run_audio_multitask_qemu.py` 通过真正的 `./ninja justrun` 运行默认 SDL、HDA 输出和四核配置，
在临时镜像中普通登录、批准 MP3 读取，并在整首播放期间反复打开 xPhoton、文件管理器、计算器和
任务管理器，切换窗口及正常关窗。它检查实际 HDA 中断、排空后的最大服务间隔、欠载计数、逐 PID
进程回收和内核错误，并保留串口和操作时间线。默认 quiet 流程实读窗口身份、焦点和几何位置，
不将启动串口记录当作窗口已就绪，也不靠窗口数量推算 AltTab 结果。播放期间不截图或启用
trace；失败时才抓取界面。KVM 不可访问的主机使用 TCG；默认显示仍为 GTK，
`--display none` 是显式的宿主兼容选项。`--build-image` 通过项目 `./ninja vdisk` 创建新测试镜像。

修复来宾长临界区后，短顿仍可发生：一次诊断的 MP3 软件欠载始终为 0，QEMU 却记录 17 次
`hda_audio_overrun`。独立 PulseAudio 播放监视器持续约 110 秒，采样速率比 1.00017、最大读取
间隔约 20.4 ms。QEMU 8.2.2 的 [HDA codec](https://github.com/qemu/qemu/blob/v8.2.2/hw/audio/hda-codec.c)
在独立定时缓存满时丢弃 8192 字节；这个丢块不会成为来宾软件欠载。

QEMU 支持该属性时默认采用 `hda-output,use-timer=off`；不支持时使用 `hda-output`。前者保留 SDL 后端及来宾 48 kHz 双声道 S16 格式，按宿主
需求经过同一 DMA 路径取数，避免该独立缓存的丢弃路径。`HDA_CODEC` 和 `AUDIO_BACKEND` 显式环境
覆盖继续生效。这没有放宽来宾失步检查，也没有增大来宾缓冲。compat 模式不会执行原 overrun 分支，
不能只凭 overrun 为零宣布通过，仍需连续试听、软件欠载计数及完整硬件排空验证。

另一次无截图基准完成 13 次应用开关、30 次实际切换和整首播放，客体欠载为 0，但将扬声器
监视器录音与原曲 PCM 对齐后，仍确认图片渲染附近有约 11–12 ms 的新增全零片段。本机
QEMU 的 SDL 输出使用 512 帧、44.1 kHz 回调，默认四段队列只有约 46.4 ms，而诊断中曾观察到
最长 78 ms 的宿主音频 timer 间隔。默认 `AUDIO_BACKEND` 因此设为 `sdl,out.buffer-count=8`，
使该主机的输出队列约为 92.9 ms，保留 SDL 后端、采样率和 timer-period；显式环境覆盖仍有效。
这是宿主供给队列，来宾八段 DMA 环及失步检查未放宽。队列增大最多增加约 46 ms 的宿主预取
和控制延迟；`played/drain` 仍只表示 HDA 已读取，不能据此声称扬声器已经播放完毕。

该默认配置曾完成一轮约 303 秒音乐、13 次应用打开/关闭（含三轮文件管理器）和 30 次
实际 AltTab，所有测试应用逐 PID 回收，MP3 欠载为 0，最大服务间隔约 111.4 ms。此后重测仍复现
约 207 ms 的实际音频服务间隔和硬件失步，因此这轮通过不能作为最终验收。该轮播放中没有
截图或调试暂停。本机无法访问 KVM，因此使用四核 TCG、GTK 及真实 SDL/PulseAudio。
扬声器监视器与原曲有 2462 个高置信匹配窗，相关度中位数约 0.9992；在参考有足够能量的
音乐段中没有新增的 ≥1 ms 双声道全零，约 289 秒匹配跨度内没有可分辨的持续媒体时移
（相关格分辨率 0.125 ms），可辨识淡出尾音也已播放。极低幅起音和尾部的 S16 量化零
不作为中断判断；这些结果不代表任意宿主负载下的实时性保证。

后续仍有微小短顿时，各 CPU 堆栈又定位到 USB 热插拔 worker 的 20 ms 轮询间隔：它通过
`delay_ms_hp` 持续忙读 HPET，每轮时间读取包含三次 MMIO。TCG 下这些访问反复争用 QEMU
主循环的锁。该 worker 现改为可调度睡眠；xHCI 服务和网络 worker 的外层空闲轮询也在释放
设备及网络锁后睡眠，避免始终可运行或忙读 HPET。设备复位和恢复流程内的硬件等待保持原样。
这些路径的实际收益需相同播放负载下的试听及进度采样验证。

关窗复测还暴露了旧生命周期缺口：原生关闭只终止窗口线程，遗留的消息线程使 PCB 无法回收。
现在关闭最后一个真实应用线程时发布异步进程终止；其它真实线程或窗口仍存活时保留进程。
回收仍由 reaper 在窗口门和 CPU 引用释放后执行。原生关闭不经过用户 `sys_exit`，因此验收匹配
已有的逐 PID `Freeing process` 记录，而不要求它输出普通返回时的 `Process ... exit` 字样。

`--caption-ui --trace` 用于诊断对照。QEMU 的 [screendump](https://github.com/qemu/qemu/blob/v8.2.2/ui/ui-qmp-cmds.c)
会同步更新图形并输出图片，本身可能延迟音频 timer；不要用连续截图替代无截图的最终播放验收。

后续按默认 SDL 后端复测时，旧的 160 ms 检查在 `advanced=1`、间隔约 166 ms 的情况下仍将
正常位置推进判为失步。现改为每次观察位置、单独检查采样间隔、就绪周期和硬件状态；主机回归
覆盖重复通知、没有 BCIS 的位置推进、连续采样下的宿主停顿、真实漏采整圈和设备完全停滞。
QEMU 的 [HDA 输出实现](https://github.com/qemu/qemu/blob/v8.2.2/hw/audio/hda-codec.c)
也将 DMA 取数限制在宿主音频缓冲的可用空间内，因此不能假定每个完成事件都按固定墙钟间隔到达。

### 间歇性长时间片与首错采集

后续复测用 `tests/audio_fault_capture.py` 在首次 `audio_failed=true` 写入时捕获各 CPU
寄存器、原始中断帧、调度队列、旧任务保存栈和 APIC/PIC 状态，早于停 DMA 和串口错误日志。
该工具仅显式诊断启用，正常多应用验收不连接 GDB。TCG 的硬件观察点会使包含观察地址的页面
写入走检查路径，不能把诊断运行的精确延迟或出现概率当作默认性能数据。

真实故障时，音频线程已经可运行、没有调度深度或虚拟运行时间债务；同 CPU 的多个短睡眠线程
也长期未调度。旧线程栈先后落在 GUI 系统调用刚开中断和关窗后的 LAPIC ID 读取，均不足以证明
这些瞬间 PC 本身阻塞了整个间隔。APIC 状态给出了更直接的证据：四个 CPU 都使用 divide-by-1
周期模式，初值却分别为 4,306,580、26,089,096、73,309,372 和 40,421,652。
QEMU 8.2.2 的 [APIC 计数实现](https://github.com/qemu/qemu/blob/v8.2.2/hw/intc/apic_common.c)
以纳秒换算该分频下的计数；CPU2 的周期约为 73.3 ms，四 tick 时间片接近 293 ms，超过音频环预算。
原校准只等待 HPET 达到 1 ms，随后仍按恰好 1 ms 换算；实际测量被虚拟机 MMIO 等待拉长时，
这个误差会永久保留在该 CPU 的周期中。

校准现使用至少 10 ms 的连续计数区间，两端都以 HPET 读数包围 APIC 当前计数读取，按实际
中点时间差换算到原来的 4 ms 周期。最多三个样本中选相对不确定度最小者；端点范围过大、
时钟停止/倒退或 APIC 计数过期时拒绝样本，轮询和总测量时间均有上限。这个改动保留 250 Hz
目标和现有调度器记账单位，不改任务或每 CPU 结构布局。启动日志逐 CPU 记录最终初值和测量范围。

正确校准后的无调试器重测仍曾出现 211.4 ms 的真实服务间隔，说明校准并非唯一延迟来源。
图形线程的 `capture_sheet_snapshot` 原来在同一次图层锁内复制所有相交图层，可能超过 15 MiB；
其它 CPU 的 GUI 线程等待同一锁时也关闭中断。`delete_sheet` 还在该锁内释放缓冲。
快照现把每次持锁复制总量限制为 64 KiB，每次重新加锁先检查 generation，再按序号重新定位图层；
不把源图层或缓冲指针带过解锁。整次捕获验证成功后才合成，失败则丢弃临时快照并重试。
删除先摘链、更新 generation，再在锁外释放独占节点和缓冲。

捕获阶段用已有的可抢占窗口生命周期门约束受控窗口发布，防止持续 EndPaint 使每次捕获都失效；
门在 alpha 合成和显示前释放。图层锁仍按段释放，不改变窗口原子 EndPaint 的提交契约。
原本完全无锁的旧绘图接口仍不提供事务帧保证；本轮不为它们扩大长临界区或增加应用限制。
主机回归在分段之间注入删除、立即释放和替换、重排及最后一段后的变更，并逐锁检查复制预算。

分段后的整曲客体回归欠载为 0、最大服务间隔约 99.6 ms，独立输出录音仍曾检出两次约 12.3 ms
的新增静音，分别位于第二个 xPhoton 和第二个文件管理器启动至窗口确认之间。第二次后，波形
对齐持续增加约 12.75 ms；录音读取没有长停采。该事实不能只凭客体欠载为零排除输出缺口，
也不能仅凭相邻应用操作或 MMIO 栈就唯一认定宿主持锁点。

`get_current_cpu` 的正常身份查询改用 CPUID 的完整拓扑 APIC ID，并继续按实际 LAPIC ID
匹配已经初始化的 CPU 队列，避免每次调度、系统调用和锁辅助查询都读 LAPIC MMIO。
x2APIC 没有有效拓扑信息时使用原硬件查询，不把高位 ID 截成八位；不使用用户可控制的 GSBASE。
图形轮询服务处理满 64 条输入时立即继续下一批，其余服务完成后睡眠 1 ms；回收器在空扫描后
睡眠 10 ms，网络信号量和消息等待只在释放 guard、确认无工作且未超时后睡眠 1 ms。
已有数据和 try 接口立即返回，争锁路径及硬件握手不变。这些改动减少空闲忙轮询，不限制应用启动。

服务线程睡眠后，还暴露了真正 BSP/AP 空闲线程一直 `pause` 的问题。
[QEMU PAUSE helper](https://github.com/qemu/qemu/blob/v8.2.2/target/i386/tcg/misc_helper.c#L84)
会退出 TCG 执行，[MTTCG 循环](https://github.com/qemu/qemu/blob/v8.2.2/accel/tcg/tcg-accel-ops-mttcg.c#L85)
随后重新取得 I/O 主循环锁；重复空转可形成极热争用。这时两轮 PCM 启动检查失败，运行期间
独立录音读取出现秒级停顿，退出虚拟机后独立 SDL 探针又正常，故没有据此改动宿主服务或重启 WSL。
正常 runtime idle 改为单个汇编块 `cli; sti; hlt`，保持 STI 与 HLT 相邻并建立中断 shadow；
`no_interrupt` 门关闭时仍仅执行原来的 pause，不擅自打开中断。实际产品 BSP、独立内核 BSP
及 AP 都使用相同 helper，启动屏障和普通自旋等待不变。BSP 空闲 TCB 在发布前明确标为
TASK_IDLE_LEVEL，与 AP 一致，不再作为普通内核任务占用时间片或计入忙碌时间。

串口屏幕叠加层也已改为短锁内追加文本和发布失效，图形线程在开启中断、退出锁后按快照重绘；
不会从格式化输出回调中同步绘制整块背景和字形。睡眠与远程唤醒则通过目标 CPU 队列锁共同发布
截止时间及 WAIT 状态，并以 CAS 保留并发终止状态，避免旧唤醒清除新睡眠或覆盖 DEATH。
相应主机回归分别覆盖实际像素写入时的中断/锁条件，以及旧唤醒、新睡眠和终止的确定性交错。

### 2026-11-04 首次软件欠载现场

恢复测试后，默认 `./ninja justrun` 完成整曲、13 次启动/关闭和 30 次窗口切换，用户试听为连续、
界面流畅，但严格检查仍记录两次软件欠载。独立宿主录音检出第三次文件管理器启动期间约
27.27 ms 的新增双声道静音，原曲对应片段并非静音，因此该轮没有验收或提交。

后续诊断在实际内核的条件欠载增量指令上设置硬件执行断点，命中时软件队列为零、HDA 仍正常。
不能用数据观察点的时序推断默认性能：原计数器与高频 receipt 写入共享内存页，在 TCG 下观察
该页曾明显扰动输入及音频服务；执行断点避免了对该数据页的持续观察。诊断不修改来宾内存或
寄存器，采集后自动恢复，最终验收另外运行且不连接调试器。

现场中 MP3 生产线程已经可运行，在 CPU1 的保存栈为睡眠返回处，距上次派发约 117 ms。
该 CPU 正在 `XAPI_IME_USER_DATA → f_stat → fatfs_cache_fill → AHCI` 路径，IF 为零、抢占深度为零，
本地时钟中断已挂起；图层、窗口生命周期及图片解码锁均空闲。输入法当前这次派发距采集仅约
4.3 ms，不能把整个 117 ms 都归给同一笔磁盘请求。共享的输入法用户存储入口现按运行时调度门
开启中断，覆盖授权、文件系统事务和可恢复互斥锁等待，返回时恢复入口中断状态；启动、致命错误
及嵌套调度临界区仍不擅自开启中断。存储权限、账户隔离及异步保存协议不变。

现场还显示短睡眠线程和生产线程的虚拟运行时间均为零。旧调度器只在 RUNNING 状态收到 tick
时计费，而睡眠先发布 WAIT 再主动让出 CPU，因此短于 tick 的实际执行可以完全漏记。唤醒信用
又会把已累计的虚拟运行时间向下重置。多条短轮询线程可因此持续领先于播放器 clone 工作线程。
调度器现按实际执行区间记账，包括主动等待前的执行，切换时补计旧线程的剩余区间，并为下一线程
建立私有的每 CPU 时间锚点，排除睡眠时间、避免重复计费。虚拟时间更新与远程唤醒共用目标队列锁，
时钟采样在锁外；唤醒信用只限制旧睡眠的滞后，保留已消耗的运行量，远程唤醒也使用目标队列的时间
基准。四 tick 时间片、250 Hz 定时器、线程及 PROCESSOR_INFO 布局不变，不扩大音频队列或为音频
专设优先级。确定性回归运行实际调度器和选择器，并用旧记账策略作对照检查短睡眠饥饿。

上述修复后的普通启动复测仍出现 HDA 活动槽未补充。第二次首错执行断点显示，MP3 软件队列已满、
欠载为零；音频后台已可运行，虚拟截止时间也早于当前线程。其 CPU 正在运行对话框读取
`/users/audioprobe/settings.json` 的普通文件打开调用中，经过 `fatfs_stat`、缓存填充和块设备读取，
IF 仍为零、时钟中断挂起；音频后台约 148 ms 未派发。图形相关锁全部空闲，因此没有继续放宽
音频失步检查或修改其优先级。

普通及原生文件 I/O 入口现共用 `FileIoSyscallScope`，覆盖已实现的文件打开、读写、目录、元数据及
描述符等待操作。它在用户寄存器/FPU 和 FSBASE 完成保存之后，按启动和嵌套调度门开启中断；
文件及 FD 生命周期引用、用户页表拷贝和权限检查保持原协议。作用域在公共信号/TLS 返回处理中
显式结束，避免在更新 FS 段与 FSBASE 的中间状态发生抢占。进程、内存映射、挂载和通用设备 ioctl
保持各自入口约束，不在任意 VFS helper 中直接打开中断。旧 `getdents` 的子项计数也移入已有目录
子项锁，和遍历使用同一份受保护链表。

### 运行期串口输出的供给阻塞现场

普通文件 I/O 修复后，两次普通启动仍在独立录音中出现新增静音，尽管 MP3 软件欠载为零、
用户试听为连续且界面流畅。因此没有据此安装镜像或提交。宿主只读 SDL 探针随后直接记录到
`pending_emul` 耗尽：回调按正常节奏执行，先补入静音尾部、下一块全部静音，之后重新获得数据。
独立录音、原曲位置偏移和缺失帧数一致，排除了仅发生在 PulseAudio/RDP 下游的解释。

不拦截 vCPU 互斥操作的进程外采样进一步发现，QEMU 主线程在供给停顿期间反复等待 BQL 和
`run_on_cpu` 的同步工作条件，而宿主运行队列等待几乎为零。一次实际停顿窗口中，供给观测
间隔约 100.45 ms；队列耗尽前约 20 ms，锁持有者 CPU0 的已验证栈前缀为
`outb → write_serial_string_unlocked → write_serial_fmt → create_user_process_with_options →
spawn_from_user → do_xapi_RunArgs → c_syscall_handler`。端口参数为 COM1 `0x3f8`，入口及退出
采样的 IF 均为零。采样只读本轮 QEMU 的内存与 `/proc`，保留不完整栈的有效前缀，未把中断
边界误当作完整函数链；这些诊断轮不计入最终普通启动验收。

这条路径原来在格式化及串口自旋锁内持续轮询 UART、逐字节输出启动日志。它既延长本 CPU 的
不可抢占时间，又使 QEMU 主线程难以及时取得 BQL 补给音频。SDL 的八块缓冲上限约为 92.88 ms，
并不因来宾 DMA 环还有空间而自动得到补给；因此来宾欠载为零不能代替输出连续性验收。

运行期串口现在通过 32 个静态流式记录槽排队，每槽 1 KiB；格式化上下文归调用者私有。
永久发送线程在元数据锁外检测 UART 就绪、按实际 FIFO 容量最多发送 16 字节，再协作等待。
正常任务在锁外承担背压，IRQ、嵌套临界区和发送线程重入只做有界入队，并记录丢弃量。
启动阶段保留有总预算的同步协助；`scheduler_stop()` 通过只写原子状态的通知切换至有界的
紧急 UART 输出，不等待工作线程或调用可能持锁的显示回调。独立生命周期锁与 TCB 回收钩子
保护未完成记录的所有者；只有任务终止且全部调度引用已释放后，工作线程才可关闭遗弃记录。
串口波特率、正常日志量、记录顺序、日志配置和提示符语义保留，音频队列没有扩大。
`tests/test_serial_transport.py` 编译实际传输、格式化和全局调度门代码，13 个 ASan/UBSan 场景
覆盖长记录、并发/IRQ 重入、FIFO 上限、阻塞 UART、启动/崩溃转换及强制结束生产者。

### 2026-11-04 最终多应用验证

- `./ninja all -j8` 集成构建通过；串口实际生产代码的 13 个 ASan/UBSan 场景、四项调度回归、
  四项真实输入离线回归通过。
- 同一份 50 项运行产物完成连续两轮普通 `./ninja justrun` 验证，保留默认 GTK、真实
  SDL/PulseAudio、`sdl,out.buffer-count=8` 和 `hda-output,use-timer=off`。本机没有 KVM，
  因此明确使用四核 TCG、8 GiB、`KVM=0 SUDO=0 DEBUG=0`，不连接调试器、不加载宿主探针、
  不启用 QEMU 跟踪，播放期间不截图。
- 每轮完整播放 303 秒 MP3，启动并关闭 8 个 xPhoton、3 个文件管理器、计算器和任务管理器，
  完成 30 次实际窗口切换；13 个进程均回收。欠载、串口丢弃记录及丢弃字节均为零，13 条启动
  日志完整。两轮音频服务最大间隔分别为 31.35 ms、100.03 ms，均低于未扩大的 170.67 ms DMA 环。
- 独立宿主录音均覆盖整曲终点和 299.35 秒尾部，无新增静音或持续时间偏移。两轮分别有
  2896、2807 个稳定匹配锚点；第二轮 84 个较弱窗口以原 48 kHz 精度复核，仅存在固定的
  62.5 微秒匹配网格相位差，复核相关度均不低于 0.9978，并未放宽通过阈值。用户确认实际
  音乐连续、界面流畅。
- 证据位于 `out/audio-resume-evidence/serial2/`、`serial3/`；两轮产物清单 SHA256 相同，
  均为 `d8c43600e0d7d8bdb74d3fd7afa469cc2a2545ea17c3c2b14e680bc0ee2f5f6a`。
  录音审核绑定对应结果及清单哈希，原镜像安装必须同时验证这些哈希。

首次串口版本普通启动在 MP3 前曾遇到 PCM 自检失败；同轮独立录音发生 64 次超过 100 ms 的
读取阻塞，其中 20 次超过一秒，而两轮最终验证均未复现，录音读取最长分别为 27.00 ms、
21.96 ms。该次异常及其尚未定位的宿主因素保存在 `serial1/`，未计入通过记录，未据此更改
音频超时、扩大队列或重启宿主服务。以上验证针对本机真实输出和实际多应用负载，不替代物理
声卡或其他虚拟机后端的验证。

### 默认 SDL 后端的宿主故障定位

重启前，本机的正常登录、Visitor 启动和文件批准均已运行到播放阶段；继续出现的
`HDA loss reason=16` 表示连续五秒没有任何 DMA 字节位置进展。独立于 XJ380 和 QEMU 的
SDL 静音回调也复现了停顿：2048 帧、44.1 kHz 的五分钟对照最初每五秒约 108 次回调，
约 110 秒后开始持续降速，最终只有 2452 次回调，最大间隔约 5.33 秒。
该对照确认了宿主 SDL/PulseAudio/WSLg 消费停顿，单凭来宾内核回归通过不能认定扬声器已恢复。

`tests/probe_sdl_audio.py` 可单独检查宿主回调。增大 SDL 缓冲、调整 PulseAudio 延迟、
更换 PA 后端和关闭 HDA codec timer 的实验在故障宿主上均未解决停顿，未安装为默认配置。
该阶段启动脚本使用 `AUDIO_BACKEND=sdl`、`HDA_CODEC=hda-output`；后续多应用修复的 codec 默认值见上节。
`run_audio_gui_qemu.py` 直接使用项目的 `qemu_cmd()`，记录实际参数；`--trace` 可记录 QEMU HDA
和音频定时器事件，`--relaunch` 在整首完成及正常退出后再启动一秒 WAV，检查第二次授权和正常退出。

最终 `ninja all` 和音频、HDA、播放器、解码器、权限客户端及设置读取专项通过。默认 HDA/WAV
故障注入回归为 `AUDIO_RUNTIME COMPLETE failures=0`，捕获峰值 7000。独立桌面测试使用
`SDL_AUDIODRIVER=dummy` 隔离宿主故障，完成整首正式 MP3、硬件排空、跳转和关闭，随后在同一
会话再次从运行对话框启动 demo、批准新的 WAV 文件读取并播放完成；两次均为 `ALL PASS` 和正常
退出码 0。结果位于 `/tmp/xj380-audio-gui-d4ebl16b/result.json`，明确记录 dummy 驱动。
这是四核 TCG 下的来宾流程验证；真实输出另按下面的重启后记录验证。

本机 WSLg 为 1.0.73.2。官方仓库的 [#1342](https://github.com/microsoft/wslg/issues/1342)
报告了相同的逐渐降速症状，[#1508](https://github.com/microsoft/wslg/issues/1508) 报告了相同
WSLg/PulseAudio/Weston 版本下的音频确认链阻塞。这是相关线索，本机尚未取得服务线程栈，
不能据此认定具体内部阻塞点。

### 宿主重启后的真实输出验证

经用户授权执行 `wsl --shutdown`、重新启动 WSL/WSLg 后，默认 512 帧、44.1 kHz 的真实
PulseAudio 回调连续运行 300 秒，共 25853 次，最大间隔 22.893 ms、速率比 1.000509，
`healthy=true`；结果为 `out/sdl-after-restart.json`。

`XJ380-audio-fixed-v3.img` 副本使用默认 `sdl,id=snd0` 和 `hda-output,audiodev=snd0`，
显式选择真实 SDL `pulseaudio` 驱动，完成普通登录、Visitor 文件批准、整首 MP3、硬件排空、
跳转和关闭，随后再次启动 WAV 并重新批准文件读取。两次均为 `ALL PASS`、进程正常退出码 0，
没有来宾 HDA 失步或 DMA 错误；用户确认能听到音乐且播放正常。完整结果为
`/tmp/xj380-audio-gui-u9u69oa7/result.json`，也保存在 `out/audio-fixed-v3-manifest.json`。
QEMU 跟踪仍记录两次 codec 内部 overrun，因此此验证不表示绝对无丢块或低延迟性能认证。

`justrun` 直接使用现有磁盘镜像；重新构建 ELF 不会更新它。需要重建镜像或使用已安装新内核
和应用的副本。`XJ380-audio-fixed-v3.img` 是保留现有镜像数据、仅更新相关产物的副本，
不包含自动化测试账户；该次没有覆盖原 `XJ380.img`。该副本已完成上述真实音频验证；
本轮多应用修复的最终镜像安装另按本轮验收产物执行。

## 2026-10-29 验证记录

- Ninja `all` 全量构建通过；构建图 28 项测试通过。
- 音频自动测试覆盖 C ABI、调用号冲突、混音/饱和、音量/静音、权限、部分写入、超时、
  句柄隔离和旧句柄撤销；用户态播放器覆盖八种整数 WAV 组合、跳转、暂停、停止、关闭线程及 fork 隔离。
  主机测试启用 ASan/UBSan；此环境禁用 LeakSanitizer。
- 四核 QEMU 临时镜像中，并发 PCM、44.1/48 kHz 重采样、硬件帧计数和排空，以及 WAV/MP3
  异步播放、完成、跳转和线程回收全部通过。捕获波形含两路测试频率，峰值 7000，符合输入混音幅度。
- 独立临时测试账户完成正常 GUI 登录、桌面和 Dock 启动，打开控制中心并连续启动三个文件管理器实例；
  期间音频后端未报告超时或补入失败。以上不是物理声卡或低延迟性能认证。
