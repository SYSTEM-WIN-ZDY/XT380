# Intel 渲染与显示输出的独立选择

## i5-6300U 实机验收（2026-11-30）

使用 464 MiB 双 FAT32 直启镜像，在 i5-6300U 的 HD 520（`8086:1916`）内屏完成测试。
Windows 收集凭证校验了两个分区上的 14 个文件以及同一次启动的两份日志。图形模块构建 ID
为 `40b70ab7462442f1ceaabb0f52933fa4c57c6597`，直启镜像 SHA256 为
`430d2b352bfda1737a121e3fbf906a85ec131601825dd6dbe58bdb4c57066f1e`。

- Gen9 BCS、RCS 精确像素及有序 BCS/RCS 自测通过。驱动与显示注册成功，首个桌面合成
  批次为 3 条 GPU 命令、0 条 CPU 命令，原生输出为 1920×1080。
- 同一驻留绘制批次完成矩形填色、位图复制和混色。六次 Paint 发布后的
  57,328 个像素回读零差异。
  窗口从 420×260 放大到 593×378 后，后续绘制从原 GPU 内容起步，回读的
  224,154 个像素零差异。
- GFXPERF 全屏用例完成，计入 257 条 GPU 渲染命令、0 条 CPU 渲染命令。
  计时在 A/B 对照结束后开始，采样窗口内记录的轮询策略均为当前策略。

| 全屏计时段 | 样本 | 中位数 | 最慢 |
| --- | ---: | ---: | ---: |
| 刷新请求到原生呈现完成 | 8 | 259.70 ms | 395.89 ms |
| 同批样本的合成与发布 | 8 | 216.18 ms | 355.76 ms |

原生呈现样本最短为 218.31 ms。另一个全屏样本记录到队列 fence 完成为
538.86 ms。实机反馈为鼠标流畅、拖窗比较流畅，体感与上轮相近。
Haswell 仍待实机验收。

原始日志、Windows 凭证和分析记录归档于工作区的
`out/gpu-integration-20261130/isolated-release/usb-window-timing/skylake-direct-boot/physical-6300u-de5e631f/`。

## Gen9.5 单屏固件显示接管

Gen9.5 可在 Pipe A、B 或 C 上接管单个线性固件主平面。B/C 要求 PG2 已开启，主平面
地址和几何参数匹配启动帧缓冲，且同一管线的帧计数已推进。检查涵盖每条管线的主平面、
叠加平面和光标，B 检查两个缩放器，C 检查一个。多管线、几何不符或停滞时使用已有
固件输出路径。

成功后，`gpu skylake display: firmware pipe=B` 或 `pipe=C` 记录所选管线。每帧仍由
RCS/BCS 执行绘制与合成，BCS 将损伤复制到私有后缓冲，同一管线确认翻页。B/C 的光标
随桌面合成。恢复固件显示时等待该管线的新垂直消隐并确认原地址，再释放私有缓冲。
寄存器布局参照 [Intel Kaby Lake PRM](https://www.intel.com/content/www/us/en/docs/graphics-for-linux/developer-reference/1-0/kaby-lake.html)
Vol. 2c Part 2 和 Vol. 12。

## 历史：6300U 显示接管失败（2026-11-21）

用户更新的 `out/6300u-log/serial-current.log` 和 `serial-previous.log` 均显示：
`8086:1916` 的寄存器、GGTT、arena、ring/status 内存映射和 BCS 启动成功，
`Gen9 BCS self-test status=0`。随后 `display-configure status=-2`，原实现停止设备且
没有注册渲染后端；GFXPERF 的 `caps=0 device=0 cpu=0` 证实桌面没有使用 GPU。

因此，本轮肉眼可见的改善不能归因于已经启用 GPU 合成。两个文件的 full 用例：

| 日志 | compose-wall 平均 / 最大 ms | fbdev-copy 平均 / 最大 ms |
| --- | --- | --- |
| current | 9.24 / 88.33 | 5.14 / 39.86 |
| previous | 17.57 / 87.58 | 9.70 / 39.80 |

这些是每次损伤操作的采样值，两个文件的样本数量不同，不能换算成帧率或直接比较加速倍数。
两轮图形调用均为零失败、零未完成。启动日志的 `-2` 尚未定位到唯一显示寄存器条件。
本轮原始文件另存于 `out/6300u-display-fallback-20261121/`，避免下次更新覆盖证据。

## 能力选择

Intel 后端先启动私有 GPU 执行队列并完成像素读回自测，再单独尝试显示接管：

1. 渲染初始化失败：不注册后端，按现有停止/隔离规则恢复 CPU。
2. 显示配置成功：注册渲染和显示回调，使用原生显示路径。
3. 显示配置返回 `G2D_UNSUPPORTED`：注册健康的渲染后端，保留固件显示输出。
4. 显示配置返回内存不足、忙、超时或设备失效：不得当成兼容性拒绝继续注册。
5. 渲染已注册但显示注册失败：必须先完成统一执行框架的 quiesce/unregister，之后才能恢复。

第三种情况记录 `renderer active; firmware display retained`。fbdev 和串口调试框仍写入
完整 RAM mirror；managed compositor 根据实际能力提交 GPU fill/blit/composite，完成后
保留既有 CPU 检查点语义。显示服务将 mirror 复制到原固件 framebuffer，不调用缺失的
原生 display callback。该模式不把固件输出算作 GPU 翻页，也不承诺零拷贝或垂直同步。

该选择只用于私有 GGTT 不改变固件显示映射的 Intel 后端。VirtIO 和 VMware 的设备重置会
影响原 GOP，继续使用各自已有的显示 owner 和恢复路径。

## RCS 与 BCS

Haswell RCS 和 Skylake Execlists 使用独立代际状态、原创 SIMD8 整数像素程序和驻留状态堆。
支持矩形、复制、格式转换及既有四种混色；不能用近似 alpha 公式替换既有 CPU 行为。
接管 RCS 后，启动时先用设备执行像素自测并回读结果。固件 RCS/context 无法安全接管时，
保留已自测的 BCS 填色和复制，混色交给 CPU。设备执行或读回失败仍遵循故障隔离规则。

Haswell 在 RCS 单引擎自测通过后，用同一组显存表面依次执行 BLT 填色、RCS 混色和
BLT 回拷。命令之间只等 GPU 完成，最后才分别回读合成目标和回拷结果。启动日志中的
`BLT/RCS resident handoff self-test` 为 0 时才启用混色。像素不一致时停止 RCS 并重新
自测 BLT。命令未确认完成时，驱动拒绝注册并保留仍可能被设备访问的 DMA 缓冲。

设备模型覆盖混合 128 操作批次、源驻留、异步完成、别名快照、显示拒绝后的独立合成、
双引擎故障隔离与停止后的固件恢复。原生 EU 字节另由 Intel IGA 固定版本解码，与 CPU
逐像素对照。上述软件验证均不能替代 6300U 的 RCS 实机验收。

## 固件显示的局部复制

首次输出、调试框更新或缺失损伤记录时完整复制可见像素。其余 fbdev 更新使用累计的半开
损伤矩形；空矩形、逆序或越界记录退回整屏。每行 pitch padding 不写入，损伤外的可见
像素保留。WC 写入完成 `sfence` 后才确认本次 generation；复制失败不确认该版本。
无更新不重复复制。渲染能力失效时通过现有 unregister/quiesce 路径退回纯 CPU。

`GraphicsGpuPresentStats` 记录 full/partial 次数、可见复制字节、失败及损伤回退；
GFXPERF 的 `display-mirror` 记录此次显示复制时间。它和 GPU upload/download 计数分别统计，
不改变 G2D ABI。对于 1280×768 测试图像，完整复制为 3,932,160 字节，24×21 的局部更新
为 2,016 字节；这验证复制范围，不代表实机帧率提升幅度。

## 显示诊断与后续验收

`gpu skylake display: request ...` 记录固件尺寸、pitch、格式、物理地址、BAR2 和 GGTT 范围。
首次拒绝记录 `reason/reg/value/expected`。先检查 PG1/PG2 和动态电源状态，再读取原有安全
寄存器；日志不额外读取会撤回翻页的 `PLANE_SURF`，也不绕过 tiled、PSR、FBC、多平面等条件。
具体原因用于后续补齐对应显示布局，不能通过关闭检查来宣称已完成显示接管。

6300U 启动新镜像后保持默认 `auto`，运行 GFXPERF 的 full/open/move/drag，并取回两份串口日志。
需要同时核对：

- BCS 自测和 `driver-register status=0`；RCS 是否通过实际像素自测，或明确保留 BCS。
- `GPU rendering with firmware display visible ... caps=...` 或原生显示成功。
- `composition ... device_commands` 非零，以及 GFXPERF 的能力、设备/CPU 命令和各阶段耗时。
- 窗口移动、透明区域、鼠标、整屏刷新是否正确；无失效、超时和恢复循环。

QEMU 的 CPU/VirGL 桌面像素对比只证明通用路径回归；Haswell 暂无实机，Skylake 的这轮
渲染、混色、显示表现均等待新镜像回传。原三后端目标仍未达到全部实机验收完成的状态。

验证入口：`test_gpu_runtime_policy.py`、`test_gpu_present_damage.py`、`test_gpu.py` 的 Intel
owner/queue/compute/GGTT 用例、`test_intel_pixel.py`，以及 `run_graphics_desktop_gpu_qemu.py`。
镜像通过 `./ninja -f build.ninja installer.iso` 构建，读回的内核和 graphics.sys 必须与实际
桌面测试二进制相符；安装器启动检查与完整安装验收须分别记录。

## 后续实机回退与修复

用户再次更新的两份日志均在第一项 RCS source-over 测试中拒绝：`format=1 swap=0 mode=0
alias=0 byte=4 expected=148 observed=68`，完成状态为 `G2D_DEVICE_LOST (-5)`。BCS 自测仍成功。
`68` 等于该测试目标缓冲区原来第 4 字节，说明至少这个像素没有得到预期更新；这不能单凭
一个字节唯一确定是调度、payload、数据访问或缓存问题。RCS 的实际硬件混色仍未验收通过。
此时根本没有到达显示配置步骤，不能再将这轮失败解释为显示布局未支持。

该轮 full 最大 compose-wall 为 278.52 / 276.70 ms，fbdev-copy 为 133.53 / 132.49 ms；
两个文件仍是 `caps=0 device=0 cpu=0`。它们不能作为 GPU 渲染变慢的测量。

`f67e9b66` 在已完成的 RCS 像素拒绝后停止两套引擎、释放旧私有资源，再重建 BCS。
用户反馈该版本的安装环境出现约 1 秒的刷新，尚无该次启动日志证明具体失败步骤。
该恢复范围过大：RCS 正确性检查失败不应额外撤销已经验证的 BCS 所有权。

当前处理只停止并确认 RCS，释放它的 context/ring/status/compute 和未发布的自测 Surface。
BCS ring、状态页、GT forcewake、PCI bus master、GGTT arena 和固件显示持续保留，
没有第二次 BCS start，也不关闭 BCS control。随后在同一 BCS 上复测设备像素；复测使用
不同的私有 ticket generation，ring 内部序号持续递增，避免重用已经接受的 fence。
只有复测成功才注册 fill/blit，不公布 composite，也不在本轮启动重试 RCS。
`RCS pixel rejection disable` 和 `retained BCS self-test` 分别记录两步结果。
停止失败、超时、丢失 mode 或未知 DMA 继续隔离并保留相关资源；BCS 复测失败不公布能力。
已经接受的任务没有被 CPU 重放。

RCS 完整自测前增加 8×2、64 字节 pitch 的独立填色探测，检查全部 64 个可见字节和不变的
padding，不读取源像素、不做除法。`RCS fill probe changed/first-mismatch` 用于区分基本
dispatch/store 与复杂混色。通过后才运行原来的全部 alpha 检查；Skylake 的完整成功路径
现在合计 89 次 dispatch / 61 个 fence，Haswell 原计数不变。基本执行问题没有被降低的
像素检查掩盖；实际硬件表现仍须通过下一轮日志判断。

即使最终没有渲染器，只要停止确认完成且后端确认固件输出仍安全，显示服务也保留 RAM
mirror 和局部 CPU 输出。它避免回到原先的直接固件 framebuffer 合成；尚未建立 owner 的
早期失败继续保留旧直接输出行为。未确认的 DMA 仍不得重新输出或释放资源。

设备模型覆盖填色错误、完成但完全不写像素、后续混色错误、别名快照后的错误、BCS 复测
分配失败和 RCS 停止拒绝。成功降级必须只有一次 BCS start、没有关闭 BCS 或 forcewake、
固件像素不变、没有遗留 RCS 自测分配，并且仍可完成 BCS fill / CPU alpha / BCS blit。
最终像素与 CPU 参考一致，设备和 CPU 命令计数分别为 2 和 1。失败用例验证不公布能力与
必要的资源保留。启动状态测试检查 CPU mirror 的目标指针与停止确认，不仅检查日志文本。
安装器源码与二进制保持 `f67e9b66`；此修正不包含安装界面改动。模型通过不等于 6300U
实机性能通过，须以新版本设备日志与实际画面核验。

## USB v2 日志后的像素与地址字段修复（2026-11-22）

本轮实机已经注册 BCS fill/blit，RCS fill 探测仍仅改变预期字节的一半；显示拒绝原因为
`primary-live-address reg=701ac value=20 expected=0`。全屏测试和用户反馈仍有明显卡顿。
本轮原始日志归档于本地 `out/6300u-pixel-lanes-20261122/hardware-log/`。

两个独立问题按 Intel 公开 PRM 的字段与指令约束修正：

- [Skylake Vol. 7 p. 768](https://cdrdv2.intel.com/v1/dl/getcontent/685888) 规定 packed V/UV
  integer immediate 的目标必须 128-bit 对齐且为 word 步长。原 `mov r2<1>:ud ...:v`
  使用 DWord 步长；新程序先在独立的 `r9<1>:uw` 生成八个 word，再扩为八个 DWord。
  所有八种模式、Haswell/Skylake 原生字节同步重生成。新解释器使用寄存器字节宽度，覆盖
  word 到 DWord 的扩展；旧 packed MOV 的 stride 和错位目标均被拒绝。
- [Skylake Vol. 2c p. 606](https://cdrdv2.intel.com/v1/dl/getcontent/685882) 将 `PLANE_SURFLIVE`
  地址定义为 `[31:12]`，低位为保留位。准入、运行验证、翻页完成等待和固件恢复统一使用
  地址掩码 `0xfffff000`，不读取有副作用的 `PLANE_SURF`。真实地址、GGTT PTE、显示电源、
  pitch、格式、其他平面、PSR/FBC/scaler 及失效后资源隔离仍按原规则检查。

显示模型增加保留位 `0x20`、`0xff0` 及翻页后低位变化，仍验证真实地址变化被拒绝、翻页
超时不释放 scanout、恢复后固件画面与页表保持。反向对照使用旧显示实现，验证同一硬件
保留位会触发旧版拒绝。程序验证另对实际旧 MOV 字节执行独立 IGA 解码并检查非法步长。
这些对照不能证明旧 EU 指令在硅片上的唯一表现，也不能证明它是本次半幅写入的唯一原因。

更新仅替换 USB 数据卷中的 `/system/mod/graphics.sys`，沿用 USB v2 的 EFI、绑定、内核和
账号。更新包的 `update/system` 用于覆盖 USB 根目录，`rollback/system` 包含原 v2 模块。
CPU/RCS 像素自测仍完整执行，失败时保留原 BCS，尚不能把此候选记为实机性能通过。

## USB v3 实机结果与局部传输（2026-11-22）

下一轮 6300U 日志（SHA256 `43124025d51a26063633e36b8db145789c7a68622f6136ac2a6d20005e7c34e5`）
已确认 RCS 全像素自测、显示配置和原生画面均成功。full/drag/move 均为 `caps=7`、
`cpu=0`，但仍有明显延迟，不能把 GPU 路径启用等同于性能验收。

Skylake 现在提供现有 ABI 3 的 `upload_region` 与显示扩展 `present_damage`。CPU 完整副本
保持不变，驱动只上传声明区域；读回也只对所读区域的缓存行同步。局部 CPU 写入前先
失效相交缓存行，避免部分行的写分配覆盖 GPU 在同一行中写入的其他像素，写入后再次
同步。缓存行遍历去重，行间未涉及的空间不作同步。

两块私有 scanout 分别累计自上次显示后未应用的损伤。每次将新损伤加入两块的记录，只
复制后台槽的累计区域，成功翻页后清空该槽。不能只复制当前帧的损伤，因为后台槽可能
仍是两帧前的内容。两个槽初次使用均完整初始化，保留固件 pitch padding；未知、空或
越界损伤使用完整画面。失败时不清除记录，原有地址验证、超时隔离和固件恢复继续生效。

缓存同步按 CPU 的 CPUID 检查 CLFLUSHOPT 支持及 64-byte 行大小；不支持时继续使用
CLFLUSH。批量 CLFLUSHOPT 后执行 SFENCE，并保留原 CPU 读写屏障，之后才允许 DMA
发布或 CPU 读回。依据 [Intel SDM Volume 2 的 CLFLUSHOPT 定义](https://cdrdv2-public.intel.com/835757/325383-sdm-vol-2abcd.pdf)
及 [优化手册的缓存行写回章节](https://cdrdv2-public.intel.com/821612/248966-Optimization-Reference-Manual-V1-050.pdf)。
不改变 DMA 映射的内存类型、MOCS、GPU 缓存策略或硬件自测准入。

`test_intel_cache.py` 用逐字节参考集合检查实际缓存行遍历及 CPUID 准入。
Skylake 设备模型执行五次含不相交区域的更新，核对每次显示的全部像素、填充字节、
实际 BCS 复制区域及局部读回，覆盖双槽交替、初次全量和无效损伤回退。镜像路径测试
同时检查 Intel 和 VMware 的局部复制、队列忙时完整重试及真实错误计数。
USB v4 仍只更新 `/system/mod/graphics.sys`，其性能改善须由 6300U 新日志和画面验证。

## USB v5 局部刷新范围

v4 实机已确认 CLFLUSHOPT 生效，GPU 混色及显示正常。v5 保持同一内核和设备初始化，
优化产品合成器的源图范围、复用与小区域选择，不改硬件像素程序或显示翻页规则。
Peek 借用仅覆盖当前损伤，偏移与 stride 在进入源图池前验证；每条命令仍由 CPU/GPU 的
相同裁剪规则约束。源图地址只用于选择复用槽，不用于跳过内容验证。空闲源图写入租约
仍由核心 API 管理，在途命令继续持有其资源，PENDING 恢复不能重放已接受的命令。

鼠标小区域允许 CPU 快速合成，随后仍交给原生显示；全屏和大面积窗口混色继续使用
RCS。CPU/GPU 路径切换与 Peek 像素由生产合成器测试核对。USB 更新包仅覆盖图形模块，
回退模块为已完成此次实机测试的 v4，实际拖动改善仍需新一轮同机测试。

## USB v6：减少遮挡绘制与短任务等待（2026-11-22）

v5 实机日志证明 CPU 小区域、RCS 混色和原生显示均在运行，但拖动仍慢。v6 的桌面计划
只基于已捕获的私有像素判断遮挡：上层完整覆盖的 32×32 tile 内所有 alpha 都为 255
时，下层才可省略。图层顺序、RGB/alpha 公式和 Peek 标记语义不变。GPU 只接收可见片段
对应的 managed Source；原始 SHEET/借用像素不传入队列。初始化和片段计算均在元数据
锁外，计划存储由现有独占合成门保护；未接受片段的游标不推进。

Skylake 等待函数增加有限短轮询，随后恢复原有睡眠等待。完整 GPU fence、BCS/RCS
状态、显示地址与页表检查以及超时隔离仍按原条件执行。硬件像素程序不变，完整自测保留。
这版更新仍仅替换 USB 的图形模块，回退文件为 v5；不更换 EFI、内核或根分区绑定。
已完成软件检查不等于 6300U 实机拖动验收。


## USB v7：保持有序的 Gen9 批内状态（2026-11-22）

每 16 个 dispatch 共用同一不超过 64 KiB 的状态区。第一个建立完整 pipeline/SBA/VFE，
后续 CURBE 与 interface descriptor 使用各自 4 KiB 页的偏移，binding table、surface
state 和 kernel 指针都指向该页。不能让 binding table 的 15:5 位偏移跨过 64 KiB。
每批或下一组的第一页重新执行完整设置，状态不会跨设备提交、重启或故障恢复复用。

依据本地核对的 SKL PRM Vol. 2a pp. 583–585、604–605 的动态状态偏移和
MEDIA_STATE_FLUSH 更新规则，以及 Vol. 2d p. 300 的 binding table 偏移范围。
命令顺序、每次写排空和读失效、WALKER 后无选项 FLUSH、最终 fence 和 context 退休
条件保留。硬件启动先执行 17 个不同位置/颜色的填充，验证共享状态和下一组 prologue；
所有原有精确像素与 BCS/RCS 故障检查仍是准入条件。独立命令消费者检查偏移、边界及
拒绝原子性，设备模型执行含混色和重叠源的 128-operation 批次并与 CPU 全像素对比。


## USB v8：像素数据的 L3/LLC 缓存（2026-11-22）

先前 RAW 像素缓冲使用 UC 表项 1。现在保留命令、状态和指令的 UC 控制，像素缓冲的
`RENDER_SURFACE_STATE` 独立选择表项 2。按
[Intel SKL PRM Vol. 5 Memory Views](https://cdrdv2.intel.com/v1/dl/getcontent/685886)
pp. 142–147 与
[Vol. 2c Registers A–L](https://cdrdv2.intel.com/v1/dl/getcontent/685881)
pp. 768–769、1120–1121，设 GAM 为 LLC-only WB、正常 miss 分配和 age 3（`0x37`），
L3CC 为 WB 且关闭 skip caching（`0x30`）。成对 L3 寄存器的未修改半部从原读数保留。

所有修改均在自有 RCS 提交的 LRI 前缀执行，前面保留对 coherent 与 non-coherent 行的
排空/失效；每个 dispatch 与最终 fence 的原有同步不删除。BCS、固件显示面和 GTT 页表
内存类型不改。L3 的分配与完整 alpha/格式/重叠源自测继续是准入条件。

如果缓存自测已完成但像素不一致，且设备仍健康、没有在途批次，换到 UC 数据表项并在
独立私有代数中重新自测。不得重放已接受票据；设备超时或失去所有权时不尝试这条路径。
失败的缓存探针页仍由设备持有，直到安全停止，UC 重试通过后可保留 RCS 和全部混色能力。
设备模型检查缓存写延后到 DC flush 才进入 CPU 可见存储、表项 peer 半部保留、缓存拒绝后
的 UC 全能力准入，以及原有故障隔离。它不能模拟或证明实际缓存带宽提升。

## USB v9：回撤缓存试验与减少复制读取（2026-11-22）

v8 实机反馈鼠标比 v7 更慢，未证明缓存试验带来所需收益。v9 恢复 v7 的 UC 表项 1、
原有 RCS 前缀和精确像素准入；不再改写表项 2，也不进行 WB/UC 二次准入。已完成的
RCS 像素拒绝仍按 v7 的规则保留已自测的 BCS，超时和在途资源隔离规则保持原样。

Haswell/Skylake 的原生 `copy` 和 `rgb_zero_alpha` 程序原先共用混色程序的输入序列，
包含一个结果未使用的目标读取及两个未使用的 alpha 提取。现在仅这两种操作省略这些
指令：数据消息由一次源读、一次目标读、一次写变为源读和写，程序从 464 减至 416 字节。
其他模式仍读取目标，源格式转换、尾部掩码、复制/混色的像素规则不改。完整 CPU 像素
对照、实际命令消费者和启动自测继续验证重新生成的机器码。这不能代替实机性能验收。


### Skylake independent cursor

The original cursor owner follows Intel SKL PRM Vol. 2a pp. 380–389, Vol. 2c
pp. 539, 555–558, 608–612, and [Vol. 12](https://cdrdv2.intel.com/v1/dl/getcontent/685893)
pp. 164–168 and 192–196. No external driver implementation is imported.

Its admission inherits the existing boot display's single active pipe, linear
32-bpp primary, no scaler/PSR/FBC, and static PG1 requirements. It reserves a
non-overlapping cursor DDB interval without reducing another plane's allocation.
For a 64-pixel linear cursor, the primary's working level-0 block watermark is
a conservative upper bound under the documented min(method 1, method 2) rule:
method 1 has the same pixel rate/Bpp, while method 2 has no larger bytes/line.
The cursor allocation is strictly larger than that bound. All cursor higher
levels are disabled; the inactive transition watermark keeps reads at priority.

The worker is the sole image/position producer. Immutable 64-KiB-spaced GGTT
slots avoid reusing an image before a buffered base update latches. Update leases
and an epoch guard stop/restart races. Retirement requires the saved live base
and two subsequent pipe frame-counter changes; an uncertain disable retains
all arena allocations. Cursor admission failure does not disable tested RCS/BCS.

The sheet transition is nonblocking at the exclusive composition gate, advances
the sheet generation, and schedules a full scene. Native visibility waits for
that scene's primary present fence; an older in-flight fence cannot enable it.
Both sheet planning and capture exclude the pointer, including application
flushes. Modal input semantics are unchanged. Physical cursor/display behavior
and the remaining window-drag latency still require hardware qualification.


### Product opaque-interior groups

On the qualified native HD 520 display, managed composition can preserve
separate fill/direct-copy and alpha groups instead of promoting every command
in a mixed frame to RCS. A conservative center-row scan of the immutable CPU
snapshot proves an opaque interior. Only LEGACY_SHEET is eligible: alpha=255
is an exact pixel copy. The interior and up to four borders are disjoint, so
their order can change without changing the output. Small or fragmented
interiors remain on the original path; no pixel is assumed opaque.

The recorder reserves capacity for the complete expansion before recording
any of it. A PENDING retry therefore cannot blend a previously accepted
border again. Sources remain managed, groups retire in queue order, and the
legacy canvas is published only after the entire rectangle finishes. The old
USB core still checkpoints each submitted group into its CPU shadow: the
three-group fixture has three downloads versus one, without extra source
uploads. This cost must be measured with the reduced RCS work. BCS-only
mode still checkpoints CPU alpha work at capability boundaries. No driver ABI,
GPU cache policy, display owner or independent cursor code changes here.

The native command-consumer test checks real BCS/RCS streams and exact final
pixels, including the reduction from 22,016 RCS pixels to 1,382 in its window
fixture. Delayed completion tests cover near-full command arrays, negative
clipping, BGRA, non-legacy alpha, borrowed-buffer mutation and readback failure.
These checks prove dispatch/ownership/pixel behavior; they do not measure
physical 6300U performance.


## Ordered Gen9 engine groups (USB update v12)

The frontend retains opaque-interior copies and exact alpha borders, but groups
commands only at device-capability boundaries. A render-capable Skylake adapter
accepts their immutable array under one core fence. It prebuilds every BCS/RCS
stream, reserves alias scratch for the entire array, and allocates disjoint RCS
state pages before publishing the first group. Later groups are submitted only
after the preceding engine's fence is acknowledged; no intermediate native
surface is read back or uploaded by the core. This uses existing ABI 3 and the
existing USB kernel exports.

Private physical tickets use their own monotonic sequence in generation ~85;
the outer ticket names the complete array. Wrong tickets cannot advance work.
Repeated polls do not resubmit an accepted prefix, and completion becomes
observable only after the final physical group. Quiesce cancels unpublished
groups and may retire native memory only after the existing two-engine stop
proof. An error or timeout does not make in-flight DMA reclaimable.

The original BCS and RCS acceptance remains unchanged. A separate small mixed
pixel test checks repeated transitions and aliases in both byte orders. A
pre-publication preparation rejection or an acknowledged pixel mismatch only
disables mixed grouping, preserving the verified single-engine RCS path; faults
or unacknowledged work still require stop/quarantine. The native command model
also tests this distinction under resource and pixel rejection.

The sheet recorder checks a 2 ms CPU-work budget after accepting a visible span.
It retains its private capture, accepted commands and exact occlusion cursor,
returns to input, and resumes without the idle polling sleep. No wait/yield or
allocation is added to a sheet metadata spin-lock section. This bounds recording
between spans, not snapshot/individual-copy execution or physical input latency.
Full frame timing and the v10 independent cursor plane remain enabled. QEMU
software desktop checks cannot establish performance on Intel silicon.


## Bounded transition progress and packed publication (v13)

The adapter probes newly posted mixed-engine work immediately and advances
acknowledged groups in the same callback. A 200 us clock budget is checked
between observations/submissions, with a separate 64-probe limit even if the
clock stops. A pending group that exhausted this window returns to one-shot
nonblocking observation until completion. No sleep, device deadline extension,
engine/context command change or unsafe intermediate completion is introduced.
A publication followed by a fault remains accepted and reports failure through
its fence; only a genuine pre-publication rejection may return a reject status.

The regression uses an independent device completion clock and the production
BCS/RCS command consumer. A v12 callback/initial-probe negative control retains
the same pixel/data path. It reproduces timer bubbles under an explicit 4 ms
caller polling interval, compares both short and slow work, verifies bounded
stalled/backward-clock observations, and checks exact pixels. Model elapsed time
is a hypothetical scheduling result, not an Intel silicon measurement.

Native trace records now include the outer core sequence, physical group index
and count, and normalized dispatch pixels (including alias snapshots). These
are immutable module-private records and do not extend the old provider ABI.
Only sampled RCS groups are traced. Poll counts now include bounded probes;
completion remains an observed endpoint rather than a GPU timestamp.

The legacy CPU publication step uses a product-only checked RGBA-to-RGBA/BGRX
packed copy, with unaligned-safe 16-byte loads/stores and scalar tails. BGRX
conversion clears alpha exactly as the generic CPU API does. Source/target
bounds, access and overlap are validated before copying; unsupported geometry
retains the generic blitter. This preserves damage/padding bytes and adds no
provider exports, allocations, metadata-lock work or native display changes.
GCC and Clang sanitizer oracles exercise exact colors and all vector tails.
The v12 cursor/input continuation and v7 native cache/shader policy are retained.


## Per-group observation windows and transparent sheet culling (v14)

Native group publication itself can consume the old callback-wide observation
budget. Start each accepted group's short observation window after publication,
with at most four transitions and 64 probes in one callback. Retain one-shot
observation after a pending group's window expires. The 200 us limit now applies
to each new group's observations, not the entire callback: submission/MMIO time,
up to five windows and scheduling remain outside any hard total-latency bound.
A completed group retained at the transition limit can be queried again without
replay. Device deadlines, accepted-fault fencing and quarantine remain intact.

The native wire/pixel regression compares both published polling policies with
an independent completion clock and explicit 230 us posting work, as well as
zero posting work and slower GPU completion. It counts physical publications to
check the four-transition limit, and verifies exact output and anomalous clocks.
These are simulated scheduling results, not silicon speed measurements.

The product compositor caches all-zero/all-255 alpha classifications over the
logical borrowed view, refreshed after byte or dimension changes. Only an
all-zero straight-alpha LEGACY_SHEET operation is omitted: the CPU formula
preserves every destination byte. LEGACY_PEEK must still execute even with
zero alpha because its legacy rounding is observable. Capacity padding never
participates in classification. Nonzero alpha, other modes and original
ownership/continuation rules are retained. A one-time file-only diagnostic
reports actual omitted rectangles and pixels; no per-frame UART output is added.


### v15 输入工作预算说明

v15 保留 v14 的 Intel 原生轮询实现。新增轮询对照输出 `max_callback_ns`，用于区分
单次 CPU 占用与总批次完成时间；该字段来自明确的设备延迟模型，不代表硅片采样。
本次产品改动在 CPU 快照相等比较和合成续作边界，未修改 EU 程序、缓存策略、显示平面
或设备失败后的隔离流程。详细行为与验收范围见 `GRAPHICS_PERFORMANCE.md` 的 v15 小节。

## Haswell 区域传输（2026-11-24）

Haswell ABI 3 适配器现在提供 `upload_region`，消费完整 CPU Surface 视图中的半开损伤
矩形，不重新创建驻留对象。首次上传、损伤历史不足或资源淘汰后仍执行完整上传；未改动的
版本不重复上传。该接口沿用同步消费借用视图、等待既有执行完成和失效后隔离的契约。

上传与读回的缓存维护只访问矩形相交的缓存行，保留 Haswell 的 `clflush` / `mfence`
指令路径。局部写入前先使边缘缓存行失效，避免 CPU 的旧缓存覆盖同一行中由 GPU 写入的
相邻像素；写入后再发布改变的行。行间填充和分配尾部不作为可见像素复制。

`test_gpu.py` 的 `test_haswell_device_ownership_and_blt_readback` 同时覆盖仅 BCS 与
BCS/RCS 两种能力、RGBA/BGRA、GPU 写入后的局部更新、行间填充、非法视图与矩形，
并通过实际统一队列验证驻留资源的损伤上传、无变化复用、损伤历史溢出和缓存淘汰。
65×17 的源资源仅改 3×2 像素时，上传计数从完整可见内容的 4,420 字节降至 24 字节，
原生分配数量不变；这证明传输范围，不是硬件延迟或帧率测量。

该改动不更换 Haswell 的显示平面、着色程序或失败恢复策略，也不改变 Skylake 输入路径。
Haswell 的硅片执行、显示翻页和故障恢复验收仍需真实硬件证据；不能据此宣布三后端目标
已经全部完成。

## Haswell 显示损伤与双缓冲同步（2026-11-24）

Haswell 的 ABI 3 显示扩展现已提供 `present_damage`。已配置的两个私有扫描输出缓冲各自
累计尚未复制的损伤并集；复制后台缓冲时包含它落后一帧的修改，只有在 BLT 完成且显示
实时地址确认翻页成功后，才清除此缓冲的待同步范围。驱动不保存生产者 Surface 的引用。

两个缓冲首次使用时仍完整初始化，保留固件行间填充。源切换、资源淘汰、损伤历史不足、
空指针或无效损伤均采用全帧复制；仅返回有效损伤的连续版本才缩小 GPU 复制范围。
`GFXPERF_INTEL_COPY` 按实际矩形统计复制字节，初始化复制仍单独计入。显示平面、翻页
确认、固件恢复与失效后隔离策略沿用原有契约，没有增加模式设置或 CPU 帧缓冲替代输出。

Haswell 设备回归通过实际统一队列，交替执行同步/排队呈现和 CPU/GPU 局部更新，检查两种
通道顺序、仅 BCS 与 BCS/RCS 配置、前后缓冲的完整像素与行间填充、源切换、损伤历史
溢出和资源淘汰。83×37 画面的可见内容为 12,284 字节；初始化完成后的同一区域 3×2
更新仅复制 24 字节，后续区域按两帧的损伤并集复制，原生分配数量不增加。这是原生命令
范围与像素一致性的协议证据，不是 Haswell 实机延迟或帧率测量。

故障回归还验证局部复制超时后持续固定 DMA 映射，即使晚到完成也不擅自释放；翻页未确认
时固定私有扫描输出，恢复失败可重试。Haswell 失效设备仍不具备自动安全重置与最新前台
画面恢复的硬件验收，本节不改变该限制，也不宣称三个后端的完整目标已经完成。
