# XJ380 音频驱动与播放验证

系统启动时依次探测 HDA、Intel ICH AC’97、Ensoniq ES1371、ISA SB16，选择一个共享输出端点。
XAudio ABI、默认设备 ID 0、枚举设备 ID 1、并发混音和用户态 WAV/MP3 播放器沿用原接口。
`GetDeviceInfo` 返回实际后端名称、原生采样率和 DMA 缓冲大小。

| 后端 | 匹配范围 | 原生输出 | DMA / 进度来源 |
| --- | --- | --- | --- |
| HDA | 原有型号及 PCI class 040300 | S16 双声道 48000 Hz | BDL、LPIB，MSI/轮询 |
| Intel ICH AC’97 | 8086:2415、2425、2445、2485、24c5、24d5、266e，I/O NAM/NABM BAR | S16 双声道 48000 Hz | 32 项 BDL、CIV/PICB，轮询 |
| ES1371 | 1274:1371，I/O BAR0；含 VMware 默认虚拟声卡 | S16 双声道 48000 Hz | DAC2 cyclic buffer / frame count，轮询确认周期事件 |
| SB16 | DSP 4.x，0x220、IRQ5、DMA5 | S16 双声道 44100 Hz | 8237 auto-init、剩余字数，IRQ 唤醒/轮询 |

所有后端使用八个 1024 帧周期。PCI DMA 限制在 4 GiB 以下；SB16 使用低 16 MiB 专用分配，
不跨 128 KiB 边界。跨会话保留并清零 DMA 存储。排空依据硬件完成确认，按源采样率累计帧数。
SB16 输出的混音器支持 48000 → 44100 Hz 下采样，并在欠载后保持有效的分数相位。
完整一圈无法观测的调度间隔、未补入周期或持续五秒不移动会停止该会话；新 Open 可重新播放。

此次同时修复了 HDA 的三个问题：不再将 class 040100 的 AC’97/ES1371 当成 HDA；
跳过没有输出能力、已断开或连接列表为空的引脚；将 VMware 在绕回瞬间返回的 LPIB=CBL
视为位置零，同一边界只计数一次。音频启动日志在 DMA 启动前输出，避免慢虚拟串口消耗首圈期限。
录音、热插拔和多设备切换不在当前实现范围内。物理声卡尚未实测。

## 运行方式

```sh
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja all -j8
AUDIO_DEVICE=sb16 DEBUG=0 SUDO=0 KVM=0 ./ninja justrun
AUDIO_DEVICE=ac97 DEBUG=0 SUDO=0 KVM=0 ./ninja justrun
AUDIO_DEVICE=hda DEBUG=0 SUDO=0 KVM=0 ./ninja justrun
```

默认仍为 HDA。`HDA_CODEC` 仅用于 HDA，宿主输出由 `AUDIO_BACKEND` 指定。
VMware 关机后可在测试副本 `.vmx` 中设置 `sound.present = "TRUE"`，并选择
`sound.virtualDev = "es1371"` 或 `"hdaudio"`。Intel ICH AC’97 与 ES1371 是不同的 PCI 控制器；
QEMU 的 `ES1370` 也不能用于证明 ES1371 驱动通过测试。

### QEMU 宿主音频自动选择

主工程 `run` / `justrun` 默认使用 `AUDIO_BACKEND=auto`。启动时先查询当前 QEMU 编译支持的
后端，再依次探测输出初始化；仅列在帮助中或存在套接字不能算作连接成功。

- `SUDO=1` 时先在终端完成 `sudo -v` 认证，等待密码不计入检测超时；后续查询和探测使用
  `sudo -n`，保留认证会话，避免在限时探测中再次等待密码。`SUDO=0` 时跳过此步骤。
- 优先 PulseAudio，依次检查 `PULSE_SERVER`、WSLg `/mnt/wslg/PulseServer` 和
  `$XDG_RUNTIME_DIR/pulse/native`。未设置运行目录时检查 `/run/user/<uid>/pulse/native`；
  未显式设置 `PULSE_SERVER` 时也尝试 PulseAudio 自身的默认连接方式。
- 然后尝试已编译的 PipeWire、CoreAudio、DirectSound、sndio，再尝试 SDL，最后是 ALSA / OSS。
  SDL 保留 `out.buffer-count=8`；`SDL_AUDIODRIVER` 未设置或为 `pulseaudio` 时先尝试通过 SDL
  连接已知 PulseAudio 服务器，然后尝试 SDL 的环境默认设置。
- 每个候选用相同的 QEMU、sudo 设置及音频环境启动暂停的无磁盘实例，仅创建 HDA 输出，
  不执行来宾代码，不创建来宾网卡、不录音、不改写镜像或原有串口日志。初始化限时五秒，
  同时检查 QMP 就绪和音频错误，防止 QEMU 报错后继续无声运行被误认为通过。
- 终端打印选中后端及被跳过候选的原因。所有候选失败时明确报错；不会自动选择 `none`、
  WAV 文件输出或需要外部客户端的 DBus / SPICE 后端。

WSLg 可直接运行：

```sh
AUDIO_BACKEND=auto DEBUG=0 SUDO=0 KVM=0 ./ninja justrun
```

显式指定任何其他 `AUDIO_BACKEND` 会跳过检测，例如
`AUDIO_BACKEND=pa,server=unix:/mnt/wslg/PulseServer`、`AUDIO_BACKEND=sdl,out.buffer-count=8`
或无声测试用的 `AUDIO_BACKEND=none`。使用 sudo 时显式传递显示和音频环境变量，
避免依赖 `sudo -E` 的完整环境保留。默认启用 KVM、关闭调试暂停；当当前用户无法访问 `/dev/kvm` 时自动使用 sudo，`SUDO=0/1` 可显式覆盖。

检测只证明启动时能够初始化输出，不代表整首音乐连续性、物理扬声器音量或运行期间服务状态
已经通过验证。上述选择逻辑仅适用于主工程启动脚本，不改变 VMware 和来宾驱动。

## 2026-11-12 实测

环境为 QEMU TCG（四核、2 GiB）及 VMware Workstation 17.6.4（四核、4 GiB、Windows 11 宿主）。
测试使用独立磁盘和串口文件。VMware 音频通过 WASAPI **指定测试 VM 进程树**的 loopback 捕获，
未捕获其他应用或麦克风。捕获证明宿主输出存在有效声音，不代表对实体扬声器进行了声学测量。

| 环境 / 后端 | WAV、并发与重采样、硬件排空 | 左 500 Hz / 右 1000 Hz 捕获 | MP3 | DMA 故障后新会话 |
| --- | --- | --- | --- | --- |
| QEMU SB16 | 通过，源帧数 48000 | 通过 | 3 秒通过 | 通过 |
| QEMU ICH AC’97 | 通过，源帧数 48000 | 通过 | 3 秒通过 | 通过 |
| QEMU HDA | 通过，源帧数 48000 | 通过 | 3 秒通过 | 通过 |
| VMware ES1371 | 通过，源帧数 48000 | 通过，500.00 / 1000.00 Hz | 30 秒通过，1423 个 DMA 周期、0 欠载 | 通过 |
| VMware HDA | 通过，源帧数 48000 | 通过，500.00 / 1000.00 Hz | 30 秒通过，1423 个 DMA 周期、0 欠载 | 通过 |

QEMU 三轮最终工作目录为 `/tmp/xj380-audio-qemu-e1nids4g`（SB16）、
`/tmp/xj380-audio-qemu-3q7k38yx`（AC’97）、`/tmp/xj380-audio-qemu-3p892w87`（HDA）。
每轮保存 `serial.log`、`capture.wav`、`command.json`、`result.json`，均为 `passed: true`。
VMware 通过记录位于本次 Codex 可视化目录的 `audio-tests/es1371-logging-fixed` 和 `audio-tests/hda-final`。
测试完成后使用宿主命令关闭副本，不将这种关闭方式记为来宾正常关机。

主工程和 OpenXJ380 独立 `all` 构建均通过。音频主机测试 17 项、HDA 测试 2 项、DMA 计划测试 2 项、
provider staging 测试 3 项、OpenXJ380 许可证检查 21 项通过。新增覆盖包括 44.1 kHz 完整帧数、
短尾音、欠载相位、DMA 绕回/超时/复用、无效 HDA 引脚、CBL 边界、慢串口，以及捕获检查器拒绝
静音、声道复制/互换和错误采样时钟。

复跑：

```sh
python3 -m unittest discover -s tests -p 'test_audio*.py'
python3 -m unittest discover -s tests -p test_hda_audio.py
python3 tests/run_audio_qemu.py --device sb16
python3 tests/run_audio_qemu.py --device ac97
python3 tests/run_audio_qemu.py --device hda
```

VMware 探针由 `run_audio_qemu.py --device-only --mp3-seconds 30` 生成。
用 Windows SDK 编译宿主工具（开发者命令提示符）：

```bat
cl /EHsc tests\capture_vmware_audio.cpp /Fe:capture_vmware_audio.exe /link mmdevapi.lib ole32.lib
```

随后在可执行 Windows 程序的 WSL 环境运行：

```sh
python3 tests/run_audio_vmware.py --disk /tmp/xj380-audio-qemu-XXXX/system.img \
  --template /path/to/audio-template.vmx --work /mnt/c/path/to/new-test-directory \
  --capture-exe /mnt/c/path/to/capture_vmware_audio.exe --device es1371
```

模板为 UTF-8 的工作配置；`--work` 必须是新的 Windows 目录。脚本复制模板到新目录，替换磁盘、
NVRAM 和串口路径并断开网络/光驱/USB。HDA 可用 `--device hdaudio`，源探针可加 `--no-fault`。

## 可启动磁盘副本

`XJ380-audio-drivers-20261112.img` 及 `.vmdk` 从现有 `XJ380.vmdk` 复制，更新普通
`out/kernel.krl`、`audio-demo` 和许可证声明，保留原有应用与系统文件。副本不包含故障注入
或替换 login 的探针；QEMU 使用写入 overlay 的方式验证它能选择 HDA 并启动正常 login。
原 `XJ380.vmdk` 和原虚拟机配置没有被替换。使用新磁盘需在独立虚拟机中附加副本，
或在原虚拟机关机后自行切换到新磁盘。

生成及验证记录保存在本次 Codex 可视化目录的 `audio-tests/validation.json`，包含产物 SHA-256。

## 来源与许可

ICH 寄存器依据 [Intel 82801AA/AB AC’97 手册](https://www.alsa-project.org/files/pub/manuals/intel/29802801_801_AC97.pdf)。
ES1371 codec/SRC 初始化参考 [OpenBSD eap.c](https://github.com/openbsd/src/blob/master/sys/dev/pci/eap.c)
修订版 1.66，保留 NetBSD BSD-2-Clause 版权及条款；新 DMA/XAudio 接入为本工程实现。
许可声明由两个工程的公共资源 staging 安装为 `/system/licenses/es1371.txt`，普通镜像与安装器共用该流程。
HDA 引脚语义参见 [Intel HDA 规范](https://www.intel.com/content/dam/www/public/us/en/documents/product-specifications/high-definition-audio-specification.pdf)。
进程音频捕获使用 [Microsoft WASAPI process loopback](https://learn.microsoft.com/en-us/samples/microsoft/windows-classic-samples/applicationloopbackaudio-sample/)。
