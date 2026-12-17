# Intel Haswell / Skylake 2D 驱动

目标是让 Intel 的矩形、位图、四种既有混色和桌面合成实际交给 GPU，并保留资源常驻、
批次与显示输出。当前尚未完成：BLT 的 CPU 模型和原生 EU 字节验证不等于 Intel 实机验收。

## 当前实现

| 组件 | Haswell Gen7.5 | Skylake Gen9 |
| --- | --- | --- |
| PCI owner | 独立支持表、forcewake、私有 GGTT | 首批精确匹配 `8086:1916`，GTI/Blit 与 Render 分别唤醒 |
| 内存 | 打包的 32 位 GGTT PTE、guard、隔离回收 | 64 位 PTE；16 MiB BAR0，8 MiB 页表别名；GGMS 取 GGC [7:6] |
| BCS | fill、同格式 copy、自重叠 scratch、批次、QWord fence | 独立 Gen9 包宽度和直环、GFX_MODE[15]/[9] 拒绝 Execlists/PPGTT |
| 显示 | 校验固件线性 primary A 后 BLT 输出 | 独立 Gen9 PLANE_CTL、64-byte stride、PG1/PG2、SRD、全平面校验后 BLT 输出 |
| EU 程序 | 7 个原创 SIMD8 整数程序，原生字节已核对 CPU | 7 个独立代际编码，原生字节已核对 CPU |
| RCS 执行 | 私有状态堆和 RCS transport 已有；尚未接进设备 owner 和能力注册 | 尚未实现原生 Render owner、逻辑上下文与 Execlists |
| 混色能力 | 生产 adapter 继续返回不支持，由统一层走 CPU | 同左，不能把离线验证的程序当作已运行能力 |
| 实机 | 尚缺 Haswell 验收设备 | 用户确认 i5-6300U 可直接启动 XJ380，可看右下角日志并外接屏；尚待本驱动验收 |

固件扫描出路径只向已验证的 framebuffer 执行 BLT，不重设分辨率、时钟、链路或 plane。
显示副本使用原固件存储，源 Surface 释放或设备缓存淘汰不能移走当前扫描出。
此路径可能撕裂，没有宣称 vblank、热插拔、多输出或 page flip 支持。

Gen9 显示代码明确使用源格式 `[27:24]`、RGB/BGR 位 `[20]`、以 64 字节为单位的
`PLANE_STRIDE`。检查电源状态后才读 PG1/PG2 寄存器，并拒绝动态 DC5/DC6、SRD、FBC、
压缩、旋转、tiled、平面 alpha、色键、panning、缩放、其他可见平面。不能沿用 Haswell 格式位或字节 pitch。

## 原创整数像素程序

`tools/gen_intel_shaders.py` 生成 `intel_pixel_*.asm`、`intel_pixel_programs.h` 和哈希清单。
汇编器是单独执行的 Intel IGA 宿主工具，MIT 许可；不向 XJ380 链接其库，也不导入 Linux i915 实现。
已核对的版本是 Intel Graphics Assembler 1.1.0，IGC revision
`03fc46a254f67cf442e8f1832dcdd1d520a64e9d`，standalone 源在 `visa/iga`。

```bash
python3 tools/gen_intel_shaders.py --iga /path/to/iga64
python3 tools/gen_intel_shaders.py --iga /path/to/iga64 --check
INTEL_IGA=/path/to/iga64 python3 -m unittest discover -s tests -p test_intel_pixel.py
```

正常系统构建只需要已生成的数组，不要求 IGA。没有 IGA 时独立解码测试会明确 skip，不能记成通过。
测试先检查存储的原生字节和哈希、用 Intel IGA 解码，再解释解码后的 SIMD 指令和消息，
与生产 CPU 后端逐字节对照；不是读取生成器中的运算表达式来声称正确。
覆盖全部 65,536 对 alpha、RGBA/BGRA 转换、不同 pitch/offset、partial SIMD 和 padding。

每个 SIMD8 线程处理八个像素。工作组 X/Y 分别选择八像素块和行；R0 保留硬件 payload。
R1 的八个 DWord 是源 pitch/offset、目标 pitch/offset、宽、高、是否交换 R/B、alpha threshold。
BTI 0 是不可变源，BTI 1 是旧目标，BTI 2 是新目标写入。copy/mixed-format 和所有混色使用整数
商与原 CPU 的截断位置，保留 LEGACY_COVERAGE 的二次 alpha、SHEET 的端点特例、PEEK 的 `>>8`。
native dispatch 必须先裁剪并保留所有资源；自重叠源需要独立快照，不能让线程覆盖其他线程尚未读取的源。

## Haswell 原生计算构件

`intel_compute.*` 将单个已裁剪操作编码成私有 4 KiB GGTT 状态页和有界命令流：

| 状态页偏移 | 内容 |
| --- | --- |
| `0x000` | 32 字节 interface descriptor：kernel、binding table、R1 CURBE、单线程、无 barrier/SLM |
| `0x040` | 不可变像素参数 |
| `0x080` | 三个 binding table 条目 |
| `0x100` / `0x140` | 源与目标 RAW 字节 buffer surface state，独立边界 |
| `0x400` | 所选原创 EU 二进制 |

命令流先 drain 写缓存、invalidate 读缓存，再选择 GPGPU，设置私有 STATE_BASE_ADDRESS、
VFE、CURBE 与 descriptor，最后 dispatch walker 和 flush。源、目标、状态页不得 GPU 地址重叠；
任何非法尺寸、地址、模式或空间不足都在写调用方缓冲前拒绝。

`intel_render_ring.*` 只处理 Haswell RCS 的启动、命令发布和完成，不拥有 PCI 设备。
RCS 与 BCS 的寄存器、fence 包不能混用：RCS 追加 PIPE_CONTROL，drain DC/render 写后存 QWord；
必须同时看到该值、head/tail 退休和 idle 才能重用字节。模糊 tail、丢状态或超时保留 DMA 与 owner。
它不创建上下文、不重设不明固件引擎，也不会因测试了命令字节就自动启用混色能力。

下一步必须在 Haswell owner 中建立 RCS 与 BCS 的共同所有权、每引擎状态与资源寿命，
预先准备整批状态、处理跨引擎依赖与 cache handoff，连接所有模式设备自测后再注册能力。
Skylake 需要独立的 Gen9 Render/Execlists 与状态布局，不能直接使用这份 Haswell 构件。

## 验证与实机记录

```bash
python3 -m unittest discover -s tests -p test_gpu.py
```

Gen9 模型检查生产 PCI/MMIO/GGTT/BCS/adapter 代码、像素、自检、原生 present、padding、
31 个拒绝布局、8 个接管后状态改变和 PG2 关闭路径。Haswell 新构件覆盖私有状态、七种程序、
512 次完整 GPGPU 流、环绕、QWord 完成和故障隔离。所有这些均为宿主模型证据。

首次 6300U 验收应保留 CPU 对照和完整匹配的 kernel、graphics、EFI 哈希。
`/config/graphics/backend.conf` 的 `cpu` 保留 CPU；`auto` 才尝试原生驱动。
可记录右下角调试框的初始化、自测和首个可见帧日志；接受 BLT 不等于所有混色已加速。
应检查登录、鼠标/键盘、窗口拖动/缩放、透明层、截图、内屏与外屏的固件启动模式，
并记录实际 PCI ID、分辨率、是否拒绝接管、原生命令计数与 CPU 回退计数。
当前共享主机只有 Microsoft 虚拟 3D PCI 设备，不能在这里证明 Intel 硅片执行。

本次文档中的实现证据以源码与专项结果为准。之前全量构建和 QEMU 桌面结果使用的是当时冻结二进制；
修正后的 Gen9/RCS 文件需要新的匹配构建和实机验收，不能复用旧二进制哈希冒充新版本。

原始 Intel PRM 与许可来源见 [GPU 文档](GRAPHICS_GPU.md#protocol-sources-and-provenance)。

## Intel Gen9.5 候选

`/config/graphics/backend.conf` 的 `intel-gen95` 选择 Kaby Lake（含 Refresh）、
Coffee Lake、Whiskey Lake、Amber Lake 或 Comet Lake 的匹配 PCI 设备。配置按 PCI ID
查找唯一匹配设备，支持同时枚举到独显的机器。Comet Lake 的核显沿用这套接口，例如
i5-10500 的 UHD 630。具体设备以读回的 PCI ID 为准。
[Intel 图形 PRM 索引](https://www.intel.com/content/www/us/en/docs/graphics-for-linux/developer-reference/1-0/overview.html) ·
[Intel i5-10500 规格](https://www.intel.com/content/www/us/en/products/sku/199277/intel-core-i510500-processor-12m-cache-up-to-4-50-ghz/specifications.html)

Gen9.5 使用私有 GGTT、BCS 和 RCS Execlists。RCS 从 slice、subslice 和 EU 熔丝计算
VFE 线程上限与上下文的 RPCS，通过自检后才注册混色和合成。BCS/RCS 批次共用常驻表面，
并验证两种跨引擎读写顺序。熔丝不可读时可继续使用通过自检的 BCS。启动日志用
`gen95 selected` 记录选中的 PCI 地址和 ID，`gen95-initialize` 记录初始化结果，
`gpu intel gen9.5: render topology` 记录 PCI ID、步进、线程数和 RPCS。
初次 BCS 和 RCS 自检在独立内核任务中运行，期间桌面继续通过 GOP 出屏。
该任务同时准备扫描缓冲或 GOP 的 BCS 映射。显示线程在一次 G2D 注册中公布绘图与
显示，绘制队列开始工作时即可提交出屏。较早的内核仍分开登记，两步各有一秒的重试期限。

Gen9.5 优先沿用 128 MiB 起始的 256 MiB GGTT 工作区。固件占用其中的页时，在硬件
报告的 GGTT 范围内寻找连续空闲区，避开所有有效页表项、已知 GOP 跨越的全部页和
保留的高地址。高地址区无法提供 256 MiB 空段时，也检查 128 MiB 以下及跨越该边界的
空段。低地址候选排除页零、已知 GOP 全部页和已启用的平铺 fence。BCS 环是工作区的
第一笔分配，其全部地址需低于 512 MiB。工作区其余部分可跨过此边界。Kaby Lake
`8086:5916 rev02` 的小空段可使用 32 KiB BCS 环，覆盖既有 ABI 3 最大重叠复制批次。
RCS 发布前分配不足则回收其私有页，保留自检通过的 BCS。停止 BCS、RCS 和
显示读取后只恢复本驱动发布过的页。启动和重启日志的 `GGTT workspace` 记录起始页、
页数与结果。宿主模型覆盖原窗口被占用、原窗口内的 GOP、较小空闲区、无可用空间，
以及停机时保留后来出现的外部映射。
[Intel Kaby Lake Memory Views PRM](https://cdrdv2-public.intel.com/723948/intel-gfx-prm-osrc-kbl-vol05-memory_views.pdf) ·
[Intel Kaby Lake Ring Buffer Start，第 768 页](https://cdrdv2-public.intel.com/723924/intel-gfx-prm-osrc-kbl-vol02c-commandreference-registers-part2_0.pdf#page=796) ·
[i915 GuC GGTT 高地址界限](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/gt/uc/intel_guc.h#L375-L395)

显示接管沿用固件模式、线性主平面和双缓冲，并检查固件帧缓冲区是否位于核显 BAR2、
活动扫描面是否匹配，以及 PSR2 控制与状态。独显承载固件显示或面板仍在自刷新时，
保留固件显示。RCS 自检通过时，显示回调在 GPU 完成合成后直接从常驻表面复制损伤区
到 GOP 帧缓冲区。合成表面可以继续供下一帧使用，输出阶段只复制变化区域的可见像素。

位于同一核显 BAR2 内的线性 GOP，可以用 BCS 复制。线性复制允许首像素落在 GGTT
页内的 64 字节边界上，快照覆盖首像素到缓冲区末尾涉及的所有页。提交前和完成后均核对
损伤经过的页表项。平铺寄存器的起止页与 GOP 区间相交时选择 CPU 复制，区间外的平铺
映射可与 BCS 复制并存。
[Intel Kaby Lake Blitter PRM](https://cdrdv2-public.intel.com/723968/intel-gfx-prm-osrc-kbl-vol11-blitter.pdf) ·
[i915 平铺区间寄存器（MIT）](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/gt/intel_ggtt_fencing.c)

启动和运行时恢复都允许在私有双缓冲内存不足时沿用已通过自检的 BCS/RCS。已分配的私有
扫描缓冲安全释放后，再核对并准备原固件帧缓冲区。设备或页表状态无法确认时进入原有恢复流程。
宿主测试分别在启动和恢复时拒绝第二块私有扫描缓冲，验证 GPU 合成与 BCS 出屏、后续两块
损伤合批、表面复用及行尾填充。

启用后记录 `gpu intel gen9.5: display-register mode=gop status=0`。停机等待引擎退休和
显示恢复后释放映射，并恢复本驱动设置的 GT 修正位。DMA 尚未退休时保留其映射。

PCI ID 和硬件寄存器按 Intel PRM 与以下固定版本的 MIT 资料核对。实现使用 XJ380 的
PCI、GGTT、提交、状态构造和显示代码。

- [i915 PCI ID 表](https://github.com/torvalds/linux/blob/v6.12/include/drm/intel/i915_pciids.h)
- [i915 熔丝和 RPCS](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/gt/intel_sseu.c)
- [i915 Gen9 硬件修正](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/gt/intel_workarounds.c) · [GT 寄存器](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/gt/intel_gt_regs.h) · [Kaby Lake 步进](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/intel_step.c)
- [i915 PSR2 寄存器](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_psr_regs.h)

Gen9.5 的串口验收记录包括：

- `GGTT bounds` 给出 GGTT 上界和被保留的 GOP 页范围。`GGTT GOP` 记录已映射页数和首尾页表项。
  `GGTT holes` 记录上下区间找到的空段，`GGTT workspace` 给出实际选中的工作区。
  `GOP copy mapping` 给出包含页内偏移的映射范围。页表项无效或变动时记录发生问题的页。
- `render topology` 附带启用 slice 的 EU disable 寄存器值和 Kaby Lake 步进修正选择。
  `renderer draw=bcs-only` 和 `renderer draw=rcs-blend` 表示已注册的绘制能力。
- `firmware display`、`firmware pipe` 和 `firmware transcoder` 记录接管前的电源、
  PSR/PSR2、活动管线、缩放窗口和物理输出时序。记录受 PG1/PG2 和 DC 状态门控。
  显示接管的通过与否仍由 `display-register` 及相应的拒绝日志确认。PSR2 拒绝记录寄存器读值和检查掩码。
  `scanout rejected reason=psr2-change` 在一次接管中首次看到记录值改变时输出。
  `first-present` 给出首帧复制方式和样本数，`retired` 记录引擎退役后固件映射和帧的确认结果。

PCI 表用于核对设备 ID。Linux v6.12 的 `include/drm/intel/i915_pciids.h` 由 Intel Corporation
于 2013 年发布，带 MIT 许可声明。步进、拓扑和 PSR2 寄存器核对使用上列固定版文件。
上述日志使用 XJ380 已有的寄存器采样与页表检查，准入和寄存器写入顺序沿用现有实现。

宿主模型覆盖 GT1 至 GT4 的线程配置、批量像素、常驻表面、主平面输出和停机恢复。
Kaby Lake 和 Comet Lake 模型还向 RCS 自检注入完成后的像素错误，确认 BCS 继续执行
填充和复制、混色由 CPU 执行、GT 修正位恢复，并逐像素比较结果。
GOP 输出覆盖 PSR2、其他显卡出图、线性页内起点、平铺区间相交及分离。两个独立损伤区更新时
保留中间像素、行尾填充和页内起点前的数据。尾部页表项变化或平铺区间扩入 GOP 时停止设备
复制。停机也核对这些条件，确认原映射仍可供软件出屏。命令执行与显示时序仍需 Gen9.5
实体机验证。

### 固件出屏采集

显式构建 `./ninja -f build.ninja out/BOOTX64-gop-probe.efi` 获取配套诊断引导程序。
与同构建的内核和根绑定一起启动后，`GOP_PROBE` 把固件入口、选模前和交接时的
模式、步长、像素格式、帧缓冲地址及长度保存到同次启动的串口日志。它还保存
候选模式、固件选模返回值和可枚举的 Active/Discovered EDID。

显式低分辨率启动请求 800×600，已有的 `BUILD_EDITION == DEBUG_VERSION` 路径为
QEMU 测试请求 1280×768。诊断引导在普通绑定启动中核对 `0000:00:02.0 8086:5916 rev02`
和帧缓冲的 BAR2 归属，模式变动时尝试恢复该固件入口的模式索引。恢复前核对候选
模式的尺寸、步长和像素格式。

固件协议来自 [UEFI 2.10 Console Support](https://uefi.org/specs/UEFI/2.10/12_Protocols_Console_Support.html)。
时序和缩放字段参照 [Intel Kaby Lake PRM Vol. 12，2017-01 Rev. 1.0](https://cdrdv2-public.intel.com/723969/intel-gfx-prm-osrc-kbl-vol12-display.pdf)。
寄存器地址以 Linux v6.12 的两个 MIT 文件交叉核对。`drivers/gpu/drm/i915/i915_reg.h`
的 blob 为 `41f4350a7c6c582ce612ec0c0d2c7d4d32b586b3`，版权为 Tungsten Graphics
2003。`drivers/gpu/drm/i915/display/intel_display_device.c` 的 blob 为
`1b46ba9855809995d8529f69b0f6f300b9ff5af4`，版权为 Intel Corporation 2023。
采集使用 XJ380 的协议及 MMIO 接口。

### A480U 首轮裸机记录

PCI 读回为 `8086:5916`、步进 `02`、`0000:00:02.0`，熔丝读回对应 23 个 EU。
固件交给内核的画面为 800×600。高地址工作区只有 43 页连续空段，BCS 自检通过后，
RCS 命令缓冲因空间不足退出，桌面回到 CPU/GOP。GFXPERF 的 G 用例完成并通过
99,840 个窗口像素比较，设备命令数为 0。直接出屏、PSR2 和原生合成待复测。

### A480U 第二轮裸机记录

同次日志确认 GOP 入口 1366×768，步长 1376 像素。选模前和交接时均为 800×600。
固件的四个候选中没有 1280×768，所以该轮没有发出 SetMode 调用。EDID 首个详细时序为
1366×768，Pipe A 同时记录了 800×600 源、1366×768 缩放窗口和 1366×768 eDP 有效时序。

GGTT 完整保护了 GOP 的 469 页，首尾页表项均存在。上下区间最大空段都为 43 页。
BCS 自检通过，RCS 在分配命令环时退出。绘图登记为 BCS-only，显示走 CPU/GOP。
G 用例 99,840 个窗口像素匹配，设备命令数为 0。碎片采样增加高低空段边界、GOP
尾部和光圈边界的原始 PTE 及存在位计数。原生模式恢复和加速显示仍需实机核验。

### A480U 第三轮裸机记录

GOP 成功选回 1366×768，内核交接、Pipe A 源尺寸和 eDP 时序一致，两块缩放器关闭。
GOP 的 1032 个页表项全部存在，尾页为 `0x407`。设备初始化退出时，固件映射和可见帧
均得到保留。启动采样读取到的 PSR2 控制和状态均未显示活动。这轮完成普通文件管理器
启动、GFXPERF 全屏及 G 用例和一轮 D 用例摘要。G 用例核对 99,840 个窗口像素，差异为 0，
实际设备命令数为 0。

该实机版本选择 `0x6a90e000` 起始的 21 页空段。这个地址超过 BCS 环的 512 MiB 上界，
BCS 环启动返回 `G2D_INVALID`，BCS 和 RCS 自检均未运行。低地址扫描记录了 20 页空段。
宿主模型用这两处空段重现实机布局，并检查完整 GOP 页、高地址空段跳过、32 KiB 环的
最大重叠复制批次及跨环尾执行。第三轮实机结果确认原生分辨率，原生加速仍待验证。

### Gen9.5 的运行时恢复

此前通过 RCS 混色自检并已接管输出的 Gen9.5，在旧队列退役、软件光标确认就绪且
完整软件画面已显示后，可以重新启动。独立内核任务在私有表面运行 BCS 和 RCS 像素自检，
桌面在这期间继续通过 GOP 输出。自检通过后联合登记绘图与显示，提交完整桌面刷新。
若启动时已确认本核显的线性 GOP 映射，显示线程会在旧引擎退役后继续使用原始页表快照。
每次软件复制检查 PCI 内存译码、两个 BAR、平铺区间与损伤覆盖的 GGTT 页表项。映射
暂时变化时保留软件画面的更新，等原映射可用后补送完整画面，再允许引擎重启或重新登记。
如果 GPU 一直用 BCS 写回 GOP，停机时映射暂时失效也可以等待恢复，因为原扫描面仍由固件保留。
宿主模型覆盖直接扫描输出、BCS 复制、第二块扫描缓冲内存不足，以及独显承载 GOP 的路径。
后者继续使用原固件映射。平铺寄存器位于 Gen9 GT forcewake 范围之外，软件恢复不需要
重新唤醒渲染引擎。
[Intel Kaby Lake 处理器寄存器手册](https://cdrdv2-public.intel.com/335191/335191-003-kbl-h-processor-datasheet-vol-2.pdf) ·
[i915 寄存器 forcewake 规则](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/intel_uncore.c#L850-L857)

恢复最多尝试三轮，间隔为 2、8、30 秒。重新登记沿用初次接管的重试期限，复用已完成的
自检和已登记的设备。串口的 `gpu intel gen9.5: acceleration restart` 记录结果及当前输出，
设备直接复制的首帧另外记录像素抽样。
