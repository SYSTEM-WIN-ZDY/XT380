# XMP3 用户态解码接口

`xmp3.h` 提供独立于声卡与播放器的同步 MP3 → PCM 解码 API，已由 `xapi.h` 引入。
实现位于用户态，不新增系统调用。`xaudio_player.cpp` 复用这套接口。

## 授权和来源

本次固定采用仓库已有 dr_mp3 0.6.39 集成快照，选择 MIT-0，保留内嵌 minimp3 的 CC0-1.0
声明。源码、许可证全文、原始及适配后 SHA-256 均位于 `third_party/dr_mp3/`；SOURCE.md
明确区分本项目已有快照和上游原版，不声称经过校验的上游提交来源。升级解码库应独立审查，
更新校验值并重复回归测试。原内核解码器未迁移。

上游：https://github.com/mackron/dr_libs 、https://github.com/lieff/minimp3 。
MIT-0 允许使用、修改和分发，不附带要求公开应用源码的条款。项目仍主动保留完整授权材料，
通过公共资源暂存路径安装到 `/system/licenses/dr_mp3/`，覆盖正常镜像和安装器临时根目录。
许可证只说明代码授权；测试和发行的音频素材需要各自有明确来源。

## API

| 函数 | 作用 |
| --- | --- |
| xapi_Mp3DecoderOpenFile | 打开并拥有一个只读 CLOEXEC 文件，关闭解码器时关闭文件。 |
| xapi_Mp3DecoderOpenMemory | 默认复制输入；BORROW 显式借用只读内存，调用者保证其生存期。 |
| xapi_Mp3DecoderGetInfo | 返回原始采样率、声道、S16_LE 格式、当前位置、总帧数和错误。 |
| xapi_Mp3DecoderReadPCM | 按需输出交错 PCM，返回帧数；0 表示可解码内容结束；负数是错误。 |
| xapi_Mp3DecoderSeek | 同步跳转到 PCM 帧，成功返回实际位置。可能从开头扫描压缩帧，大文件须在工作线程执行。 |
| xapi_Mp3DecoderClose | 撤销句柄并释放输入、解码器与缓冲。 |

使用顺序：Open → GetInfo → 循环 ReadPCM → Close。结构需先设置 size/version。
容量、位置和计数全部以 PCM 帧为单位；一帧包含所有声道的同一时刻采样。
Open/Read 每次的源数据读取预算为 4 MiB，超出返回 -E2BIG，防止损坏输入无限扫描。
Seek 是显式同步操作，允许扫描整个有限长度输入，并在接近目标时恢复 PCM 合成。
ReadPCM 每次最多返回 4096 帧，调用者必须处理部分返回。总帧数初始为
`XMP3_FRAMES_UNKNOWN`，直到 EOF 才发布累计帧数；不在 Open 时扫描整个文件。
这包含解码库输出的编码延迟/尾部填充，当前不承诺 gapless 裁剪或编码器原始时长。

文件和内存输入均支持跳转。已知总帧数时越界 Seek 返回 -EINVAL；未知长度且 Seek 失败时
返回错误并保留错误状态，成功 Seek 可以清除状态。I/O 错误在有已解码帧时先返回帧数，后续
Read 返回负错误。库可能跳过损坏帧或尾部垃圾；本接口不是 MP3 格式严格校验器，不能仅用 EOF
判断文件没有损坏。文件长度在打开时固定，之后截断导致的提前短读返回 -EIO。

每进程最多 32 个实例，每实例解码器动态缓冲限制 1 MiB；复制/借用的内存源上限 64 MiB。
同一实例并发调用返回 -EBUSY，包括 Close；调用者应重试或串行使用。不同实例独立。
句柄不暴露第三方结构或指针，关闭后失效。fork 子进程的继承句柄返回 -EBADF，
在 exec 前尝试重新打开返回 -EOPNOTSUPP，防止使用复制的用户态锁状态。

## 播放器和构建

解码支持 MPEG Layer III（启用 DR_MP3_ONLY_MP3），保留原始采样率与单/双声道。
解码库关闭托管文件 I/O 和专门的 SIMD 优化，使用 XAPI 文件调用。
12 kHz MP3 在播放器中通过二倍采样保持转换到 XAudio 支持的 24 kHz；独立解码 API
仍报告并输出原始 12 kHz。其他受支持采样率直接交给现有 PCM 音频流。

`out/xapi/libxmedia.a` 包含独立解码、播放器和工作线程对象，链接器按符号需要抽取。
普通应用不再强制包含 MP3 解码代码。Ninja 使用链接组处理原有“运行时先于应用对象”的顺序。
手动链接时在应用对象后放置 libxmedia.a 和 XAPI 运行时/分配器，或使用链接组。

`out/mp3-decode.elf` 是不打开声卡的解码示例，正式镜像安装为 `/apps/mp3-decode/mp3-decode.elf`。
未传参数时读取 `/xmp3-test.mp3`，可通过运行对话框传入其他文件路径。

```sh
python3 tools/gen_ninja.py --out build.ninja
ninja -f build.ninja build_xapi out/mp3-decode.elf out/audio-demo.elf
python3 -m unittest discover -s tests -p test_xmp3.py -v
python3 -m unittest discover -s tests -p 'test_audio*.py' -v
```

独立测试使用宿主机 libmp3lame 生成自有正弦波输入（不将编码库链接到系统），覆盖
44.1 kHz 和 12 kHz、文件/复制/借用输入、PCM 一致性、部分读取、EOF、Seek、过期句柄及 fork。
测试启用 ASan/UBSan；环境不支持 LeakSanitizer 时禁用其检测。输入损坏、流式网络输入、
自由码率与大量编码器组合还需要扩大语料；本次未引入 Feed/Finish 网络输入接口。

## 验证记录（2026-10-30）

- 重新生成构建图后，`ninja -f build.ninja all -j8` 通过。
- 独立解码、音频及构建图测试共 36 项通过；解码和播放器宿主测试启用 ASan/UBSan。
  独立解码包含 44.1/12 kHz 的单、双声道输入；WAV 播放器回归包含四种位深的单、双声道。
- 四 CPU QEMU 未配置声卡时，`mp3-decode.elf` 解码 44.1 kHz 单声道并 Seek 成功，
  串口报告 `XMP3 PASS`，累计输出 13824 帧（包含编码延迟和填充）。
- 四 CPU QEMU 配置 HDA 后，`audio-demo.elf` 播放 12 kHz MP3，完成硬件计数、
  Seek 和工作线程关闭，串口报告 `XAudio: ALL PASS`。
- 链接符号检查确认普通 login 应用未包含 MP3 解码器，独立解码示例未包含播放器工作线程。

QEMU 验证使用临时镜像副本；上述记录不代表对全部 GUI 应用或所有 MP3 编码组合的运行回归。
