# NVIDIA 原生 GSP、常驻 G2D 表面与显示输出

## Blackwell 启动

试验后端覆盖 R570.190 PCI 表中 19 个 GeForce RTX 50 桌面和笔记本设备 ID，含
RTX 5060 Laptop（`10de:2d19`、`10de:2d59`）。写入 FSP 前同时核对 PCI 配置空间和
`PMC_BOOT_42` 芯片标识，允许共用 GB202 固件的 GB202、GB203、GB205、GB206 和 GB207。
[NVIDIA R570.190 PCI 列表](https://download.nvidia.com/XFree86/Linux-x86_64/570.190/README/supportedchips.html)

协议版本固定为 NVIDIA Open GPU Kernel Modules `570.190`。启动任务提交该版本
完整的 936 字节 `GspSystemInfo`。其中 Blackwell GB20x 的 PCI 配置空间镜像位于
BAR0 的 `0x92000`，Turing、Ampere 和 Ada 位于 `0x88000`，两个窗口均为 4 KiB。
[R570.190 PCI 镜像架构分派](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/generated/g_kernel_bif_nvoc.c#L767-L775)

`GspSystemInfo.bIsPassthru` 是虚拟机接管物理 PCI 功能的标志。XJ380 原生路径填零，
宿主启动模型按报文偏移检查四代显卡收到的值。屏幕由哪张显卡驱动仍由独立的 `bIsPrimary`
字段和控制台显存信息表示。
[R570.190 直通识别](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gpu.c#L3974-L4023) ·
[R570.190 GSP 报文](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/vgpu/rpc.c#L9583-L9586)

Blackwell 在 PCI 功能唤醒后先等板载 FSP 完成安全启动，再读取显存保护区 WPR2。
若保护区已经被占用或寄存器仍不可读，分别记录 `wpr-active` 或 `wpr-read`，在分配启动
DMA 前退出。固件装入主机内存后，发布 FSP COT 前还会复核该寄存器。
[R570.190 的 FSP 就绪信号](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/fsp/arch/blackwell/kern_fsp_gb202.c#L46-L80)

发送 COT 并收到 FSP 应答后，主机等待寄存器开放，
检查 FMC 邮箱，在保护解除后写入签名引导描述中的应用版本。RISC-V 启动且收到
`GSP_INIT_DONE` 后，用 `SET_GUEST_SYSTEM_INFO` 确认固件接受 R570.190 的 RPC 版本
`0x29.0x0c`。随后发送 `SET_GUEST_SYSTEM_INFO_EXT`，提交 `r570_00` 分支和
PCI 域、总线、设备号。收到匹配的扩展应答后，用 `GET_GSP_STATIC_INFO` 读取显存容量和引擎能力。
`gsp-rpc-version` 记录固件的版本拒绝或返回的其他版本。
`gsp-guest-info-ext` 记录扩展握手被拒绝或超时。
引导和静态查询期间处理 GSP 请求的寄存器写入、按位修改、轮询、延时和保存。整条序列先通过长度、
指令与 BAR0 地址检查，再访问本卡寄存器。Turing、Ampere 和 Ada 的序列也支持 Falcon
复位、启动与等待停机。Blackwell 的特权复位和各架构的休眠恢复仍属于未实现的电源管理路径。
通道建立、提交和完成等待同样处理固件发来的寄存器操作。驱动在主机工作区校验并执行整条序列，
继续等待对应的 RPC 应答或 GPU 完成信号。绘制队列使用 G2D 的设备超时约束延时和轮询。
[R570.190 运行时事件处理](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gsp/kernel_gsp.c#L1458-L1466)
设备已经接管 DMA 时，序列失败会保留相关缓冲区。成功日志里的 `boot-seq` 是执行的序列数。
同步 RPC 同时匹配函数和序号，只有匹配的应答才写入调用方缓冲区。
其他 RPC 的迟到应答由接收端消费。接收端先把整条记录复制到主机存储，再校验同一份副本。
队列指针和数据分开到达时，接收端最多尝试三次。记录完整且校验通过后才推进消费指针，
RPC 应答和固件事件均使用已校验的副本。
命令队列满时，驱动先处理已经到达的通知与寄存器操作，再等固件释放槽位。等待槽位与匹配
应答共用一次 RPC 的时间预算。槽位始终不可用时记录 `gsp-command-queue-full`，请求仍可重试。
释放通道时，在收到匹配的成功应答前保留显存和页表。
[R570.190 命令队列发布](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gsp/message_queue_cpu.c#L511-L577)

若状态队列重复发布近期已消费的记录，接收端会等同一队列中的预期记录通过校验，再一起推进读取位置。
旧记录单独出现或后继记录仍在传输时，读取位置保持在原处。握手、CE 拷贝和 GR 批次
在各自的等待期限内继续检查队列。后继事件中的硬件故障仍会阻止新提交。
[R570.190 启动事件与解释器](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gsp/kernel_gsp.c)
[R570.190 版本握手与扩展请求](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/vgpu/rpc.c#L8084-L8214)
[R570.190 队列接收](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gsp/message_queue_cpu.c#L597-L710)
[R570.190 FSP 到 GSP 交接](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gsp/arch/hopper/kernel_gsp_gh100.c#L841-L928)

每个 LibOS 日志缓冲的首字为初始写入位置零，之后是 DMA 页地址表。Turing 的 LibOS2
发布四个日志区，后续架构还发布 `LOGKRNL`。 [R570.190 日志页地址表](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gsp/kernel_gsp.c#L2823-L2842)
[R570.190 Blackwell 特权复位](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gsp/arch/blackwell/kernel_gsp_gb100.c#L63-L85)

CE 和 GR 都读取完整的 FIFO 设备表，再从固件标记为可由主机提交的引擎中选择运行队列。
每页最多 32 条，最多八页。独立 CE 的选择会同时考虑所有页中的 GR 队列。页计数越界时
在创建通道前结束初始化。宿主模型在有效引擎前加入固件专用的 CE 和 GR，检查通道仍能完成像素自检。
独立 CE 还需通过物理能力查询，确认支持系统内存传输且未标记为同步图形 CE。若固件明确回复
不认识第一次能力查询，则沿用 FIFO 拓扑选择。查询超时时，在分配通道前退出。
[R570.190 FIFO 分页](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/common/sdk/nvidia/inc/ctrl/ctrl2080/ctrl2080fifo.h#L565-L594)
[R570.190 CE 能力位](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/common/sdk/nvidia/inc/ctrl/ctrl2080/ctrl2080ce.h#L90-L125) ·
[R570.190 物理查询](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/ce/kernel_ce.c#L545-L562)
[R570.190 主机引擎标志](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/interface/gsp_abi_check.c#L108-L124) ·
[R570.190 FIFO 运行队列统计](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/fifo/kernel_fifo.c#L2143-L2146)

任务找到独立的拷贝引擎后，通过 GSP 分配显存和 GPFIFO 通道。第一批命令写入种子图案，
第二批命令在同一块显存上执行两次纯色矩形填充、两次带行跨度的位图拷贝和整面读回。
每批使用一次硬件完成信号。读回检查全部 1024 个像素，包括矩形之间的原始图案。

`nvidia-gsp` 使用一个私有测试表面，读回完成后释放通道和测试资源。
`nvidia-open` 对常驻通道执行拷贝与计算像素自检，根据通过的引擎注册 G2D ABI 3 能力。
GPU 表面跨批次保留，由 G2D 的现有缓存与内容版本跟踪。CPU 更新的多块损伤合批上传。
当空闲显存足够但没有连续空间时，G2D 工作线程将表面的整理操作合为一个 CE 批次。
狭窄间隙使用预留的 1 MiB 显存中转。表面的新地址在完成信号后生效，通道超时则由 G2D
隔离，待设备确认完成后再回收。模型回归覆盖搬移后的像素、填充与混色合批，以及原生和 GOP 出屏。
矩形填充和不同表面间的同格式位图拷贝可在一批提交中执行，支持 RGBA 和 BGRA。
非紧密矩形先填一行，再使用有依赖顺序的 CE 拷贝扩展到余下各行。
拷贝和计算队列在提交新批次及确认批次完成前检查 GSP 已发布的通知。上一批完成后到达的硬件故障
会阻止更新 GPFIFO 和提交门铃。队列仍能正常通信时，驱动等在途任务的完成信号，再请求 RM 注销
所属客户端。只有收到同函数、同序号的成功注销应答后才释放 DMA 页，随后由现有 CPU 路径重绘。
RM 回复 `NV_ERR_BUSY_RETRY` 时，驱动保留客户端和 DMA 页，交给下一轮恢复重试。
在途任务尚未完成、应答缺失或消息损坏时，相关 DMA 页继续保留。
[R570.190 忙状态码](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/common/sdk/nvidia/inc/nvstatuscodes.h#L32)
若一次通知处理达到队列上限，同步 CE 传输会等剩余通知处理完再发布原批次。
启动自检、表面上传和读回、独显直出和混合显卡输出共用这个流程。提交等待与完成信号共用
每批 2 秒的期限。若排空通知前到期，会报告 `copy-gsp-queue` 超时，且该批命令未提交。
GR 绘制批次遇到积压时会保留已编码的命令，并在后续查询完成信号时继续处理通知。
通知排空后才更新 GPFIFO 写指针并触发门铃。若此时发现硬件故障，或等待已达 1 秒，
批次不会提交。清理仍需等 RM 确认注销已登记的通道。
完整的 v17.00 日志若报告 Xid 92（已纠正 ECC 错误频率）或 154（恢复动作摘要），
固件握手和绘制继续进行。引擎恢复事件、MMU 故障以及无法确认的错误日志仍会停止新提交。
[R570.190 错误日志记录](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/generated/g_rpc-structures.h#L1458-L1467)
[NVIDIA Xid 目录](https://docs.nvidia.com/deploy/xid-errors/latest/analyzing-xid-catalog.html)
建立通道期间收到硬件故障时，驱动停止新的登记和提交，继续取回已经发出的 RPC 的应答。
如果应答确认客户端已建立，驱动先注销客户端，再释放已登记的页表及 DMA 缓冲区。
期限内始终没有收到匹配应答时，无法确认归属的已发布页面继续保留。
[R570.190 同步释放 RPC](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/vgpu/rpc.c#L3098-L3125)
[R570.190 通知处理及应答匹配](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gsp/kernel_gsp.c#L1713-L1766)
外部页目录通过 R570 的专用 RPC 54 发布，使用该版本的 PASID 和页目录参数布局。

## Blackwell 计算通道

R570 先提供引擎、运行队列和上下文缓冲区要求。主上下文和桌面表面共享一块显存区域。
拷贝引擎清零显存中的上下文页并上传常驻设备程序，然后驱动创建模板图形上下文。实际计算通道
单独安装本地上下文并设置 GPFIFO，计算和拷贝地址空间映射到同一批显存表面。
PM 与补丁缓冲区各按固件表中对应条目的尺寸和对齐分配。可选条目的尺寸为零或
`0xffffffff` 时跳过分配，主上下文和补丁缓冲区仍是建立绘制通道的必要条件。
[R570.190 PM 缓冲区](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gr/kernel_graphics_context.c#L1261-L1292) ·
[R570.190 不支持的缓冲区标记](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gr/kernel_graphics.c#L3767-L3773)

FECS 事件缓冲区使用具备 CPU 缓存一致性的 DMA32 系统内存。物理基址和 GPU 虚拟基址都按固件
要求对齐，`PROMOTE_CTX` 使用对应的系统内存属性。驱动在计算批次结束、两个 GR 客户端均收到释放
确认后回收该缓冲区。 [R570.190 FECS 内存类型](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gr/kernel_graphics.c#L171-L181) ·
[R570.190 上下文内存属性](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gr/kernel_graphics_context.c#L1814-L1849)

模板根页表在 4 GiB 处为 R570 固件保留 512 MiB 的 GPU 虚拟地址，桌面映射在独立分支。
固件接管保留区后，驱动校验桌面映射的上级目录再创建通道。
[R570.190 保留区定义](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/generated/g_gpu_vaspace_nvoc.h#L96-L98)

原生 `sm_120` 设备程序实现矩形填充以及现有 G2D 的六种混色和四种位图规则。
QMD v5 为每个任务保留参数与常量区，最多串接 128 个任务。整批包含填充、位图和合成时，
在同一计算队列按原顺序执行，末尾发布一次完成信号。上传及 CPU 检查点通过拷贝引擎完成。
同一常驻表面内的混色也能入批，前提是裁切后的源和目标字节范围互不重叠，检查时计入行跨度。
生成的设备指令随源码保存，日常构建无需 CUDA 工具。

计算自检连续两次使用同一对显存地址。每次由拷贝引擎写入不同的源和目标图案，计算通道
执行混合批次，再由拷贝引擎读回整面。两次合计核对 2048 个字，包括着色区和行尾填充。
读回一致后，桌面可提交原生混色和 Peek 遮罩。计算通道安全释放后可保留拷贝加速，
未退休的计算任务继续保有两条通道的共享显存。

## 显示输出

多显卡时，`nvidia-open` 先核对 PCI BAR 与 GOP 完整帧缓冲区间，包含每行的 pitch 填充。
唯一可容纳整个帧缓冲和显存保留区、且拷贝引擎资源齐备的显示卡优先启动。
日志以 `desktop-console-target` 记录所选 BDF。多个显示设备的 BAR 与 GOP 重叠时，
`desktop-ambiguous-gop` 记录重叠设备数，驱动从 BAR 与 GOP 完全分离的设备中尝试混合输出。
混合输出按 Blackwell、Ada、Ampere、Turing 排序，优先级最高的架构有多个可用候选时
`desktop-multiple-targets` 记录拒绝原因。选卡阶段只读取系统的 PCI 枚举信息。
[UEFI GOP 帧缓冲区间](https://uefi.org/specs/UEFI/2.10/12_Protocols_Console_Support.html#graphics-output-protocol)

`nvidia-open` 可以接管由目标 NVIDIA GPU 输出的 GOP 画面。启动时观察既有扫描头，
请求 GSP 保留控制台显存，再确认 GOP 像素地址落在保留区内。页表映射覆盖整个画面的显存页。
Blackwell 在 50 至 200 ms 的窗口内确认 LOADV 帧计数向前推进。寄存器读取错误或计数复位会清除
该头的观测结果。GSP 初始化后再次检查原先确认过的扫描头。
[R570.190 Blackwell LOADV 计数器](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/common/inc/swref/published/disp/v05_01/dev_disp.h#L57-L61)
GOP 起点位于页内时，拷贝引擎从首个像素的实际偏移开始读写，保留画面范围外的字节。
引擎只读核对分布在画面中的 128 个样本，按 GOP 像素的 RGB 分量确认直出的 GPU 地址。[UEFI GOP 像素格式](https://uefi.org/specs/UEFI/2.10/12_Protocols_Console_Support.html#graphics-output-protocol)

对角线采样为单色时会查找包括屏幕中央的颜色差异，
使仅中央面板已有内容的登录画面也能完成验证。当画面仍是单色或恰在变化时，
`scanout-console-deferred` 表示先通过拷贝引擎回读，再经 GOP 显示已经由 GPU 合成的画面。
显示提交完成后最多每 250 ms 重试一次只读比对。日志记录 `deferred-console` 的比对结果，成功后
后续帧直接由拷贝引擎写入原扫描缓冲。`scanout-console-gop` 表示启动时直出校验被拒绝，
后续仍通过 GOP 显示。延后比对发现像素不符时也继续经 GOP 显示。

合成结果保留在 GPU 设备表面。直出把整帧或一组损伤矩形送到固件原有的扫描缓冲，
一批使用一次完成信号。扫描参数由固件设置，提交完成表示拷贝已退休。重新设置显示模式、
热插拔和垂直消隐翻页仍待实现。

GOP 由 NVIDIA 承载时，出屏前核对启动时的 PCI 设备、译码、供电和 BAR 地址。Turing、
Ampere 和 Ada 还核对 BAR1 仍使用启动时的物理映射。CE 在处理固件序列后、提交前再次
验证绑定，并在完成信号到达后复核。若 CE 回读期间映射变化，软件路径保留原画面。
BAR0 仍有效时可以退休通道。CPU 出屏等待原 GOP 绑定恢复，再发布新画面。
[NVIDIA BAR1 寄存器定义](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/common/inc/swref/published/turing/tu102/dev_bus.h)

混合出屏会记录完整 GOP 区间唯一落入的显示设备 BAR。识别到该 BAR 时，CE 批次提交前、
固件事件处理后和栅栏完成后复核承载 GOP 的设备身份、内存译码、PMCSR 和 BAR 基址。
设备失联或发生变化时，`output-binding` 记录失败阶段和 DMA 状态，本帧保留原 GOP 内容。
CE、GR 仍由 NVIDIA 的 RM 通道管理。通道退休后，CPU 出屏也等原 GOP 绑定恢复，再发布完整帧。
当 PCI 枚举无法唯一标定完整的区间时，`gop-owner` 记录原因，继续使用现有固件映射。

配套内核在一次 G2D 注册中同时登记已自检的 NVIDIA 绘制通道和显示输出。首次启动和
运行时恢复都使用这一路径，绘制队列即使立刻收到任务，桌面也已经可以提交出屏。
使用较早的内核时，驱动沿用分开登记的流程。

需要从软件画布提交像素时，注册了局部显示能力的 NVIDIA 驱动会复用上一帧的表面，
按已发布的损伤矩形复制和上传。首帧、诊断面板变化或提交失败后的重试会重新同步整帧。

启用计算通道时，NVIDIA 驱动尝试保留与紧密整帧大小匹配的系统 DMA 缓冲区，上限为 32 MiB。
连续分配失败时尝试以 2 MiB 为单位分配，由页表映射为同一段 GPU 虚拟地址。CPU 按物理块边界
读写每行。图层上传、检查点读回和混合显卡输出按顺序复用该缓冲区，直出扫描缓冲使用独立地址。
宿主模型拒绝整块 DMA 分配时，1920×1080 图层整面上传、检查点读回和混合输出各使用一次
拷贝引擎提交。混合显卡输出在完成信号到达后，把更新的行交给承载屏幕的 GOP。

分块分配失败时释放已分配的块，使用 768 KiB 分段传输。一次 CE 拷贝已能容纳全部损伤区时，
完成信号到达后直接写 GOP。需要多批时，先在普通内存保留每批完成的像素，等所有 CE 批次退休后
再发布损伤区。相距较远的矩形紧密排列在暂存区。若重叠区域共用外接矩形的行布局能节省空间，就使用该布局。
固定使用 GOP 输出时，暂存分配不足会保留上一帧和当前损伤，稍后重试。任一 CE 批次失败时，
已完成的条带也不会覆盖上一帧。
创建计算通道时，宿主分配失败或固件明确回复
`NV_ERR_NO_MEMORY`，驱动会在确认计算和拷贝通道均已释放资源后，以分段传输重试一次。
初始化过程中，固件回复 `NV_ERR_BUSY_RETRY` 时，启动任务在设备恢复时限内再次发起注销。
只有依序确认实际计算、模板和拷贝客户端已释放，才回收 DMA 并重建通道。
拷贝通道在计算通道建立之前遇到内存不足时，同样先等拷贝客户端释放确认，
再以分段缓冲重试完整的拷贝和计算通道。分段缓冲仍不足时才尝试仅启用拷贝。
后台启动任务完成自测后，桌面线程先登记渲染器，再登记显示输出。显示登记持续忙或不受支持时，
已登记的渲染器继续可用，画面仍由 GOP 发布。设备故障时保留仍可能被 GPU 访问的 DMA 页。
旧通道确认退休、完整 CPU 恢复帧可见后，才允许重新启动通道。[R570.190 状态码](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/common/sdk/nvidia/inc/nvstatuscodes.h#L110)

第一次整帧经 GOP 显示、或第一次直出提交退休后，拷贝引擎从常驻源表面取回八组像素，
与实际更新区域的 RGB 字节比对。`first-present` 记录采样区域和结果。直出首帧若与 GOP
可见画面不符，拷贝引擎会独立读回扫描缓冲内本批各区域的样本。扫描缓冲和常驻源表面一致时，
`scanout-frame-alias` 表示本次启动改用 GOP 发布同一批损伤区域，绘制和合成继续由 GPU 执行。
扫描缓冲内容不符、读回失败，或 GOP 再发布后仍校验失败时，进入设备故障恢复。
普通直出通过校验后，后续整屏和局部刷新继续使用一次显示提交。

## Ada 和 Ampere 的 GSP 引导、绘制与输出

`nvidia-gsp` 依序查找 Blackwell、Ada、Ampere 和 Turing，并选用匹配架构的单张设备。
Ada 候选取自 R570.190 列表中的 25 个 GeForce RTX 40 设备 ID，Ampere 候选取自 45 个
GA10x GeForce RTX 30 设备 ID。读回的 `PMC_BOOT_42` 必须与候选架构匹配。
[NVIDIA R570.190 PCI 列表](https://download.nvidia.com/XFree86/Linux-x86_64/570.190/README/supportedchips.html)

探测读取 GSP 容器中的 `.fwsignature_ad10x` 或 `.fwsignature_ga10x`，核对 570.190 版本和
对应的 AD102 或 GA102 Bootloader、SEC2 Booter 装载范围，再从设备 PROM 读取 VBIOS 和签名 FWSEC。
VBIOS 解析包括 InfoROM 前缀、PCI 扩展映像、BIT 校验和以及固件的 DMEM 命令区边界。
驱动按板上熔丝版本分别选定 FWSEC 和 SEC2 的签名。探测日志记录文件大小和熔丝版本，
缺少对应签名时记录 `falcon-fwsec-signature` 或 `falcon-sec2-signature`。

若 Ada 固件报告 eRoT 正在控制板载 EEPROM，完整引导在读取 PROM 前等待交接。
驱动在保护区空闲时提交请求，并给固件最多 5 秒应答。仅检查启动输入时使用已有授权。
`falcon-vbios-eeprom-grant` 记录等待授权、超时或寄存器不可读，`detail` 为末次状态值。
[R570.190 Ada EEPROM 交接](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/bif/arch/ada/kernel_bif_ad102.c#L34-L87)

当另一块显卡承载 GOP 且 NVIDIA 卡的 PCI 资源完整时，启动任务会在确认
板载固件就绪、显存保护区尚未被占用、扫描头静止后执行引导。首先通过 GSP Falcon 执行
签名 FWSEC，校验其建立的 FRTS 地址，然后把 GSP 切换至 RISC-V，通过 SEC2 Falcon 执行签名 Booter。
`stage=gsp-static-info status=0` 表示已收到 GSP 初始化通知和显存、引擎能力响应。

当 Turing、Ampere 或 Ada 承载 GOP 时，`nvidia-open` 可接管 BAR1 内页对齐的帧缓冲区。
GSP 的控制台保留范围从显存地址零覆盖至帧缓冲末页，并按 64 KiB 向上对齐。
引导前后均检查 BAR1 的物理映射始于显存地址零，以及原有活动扫描头仍在运行。
GSP 返回的首段显存须覆盖请求范围、独立保留且允许扫描。拷贝引擎只映射实际帧缓冲页，
通过可见像素比对后启用直出。
`falcon-console-bar1-before` 和 `falcon-console-bar1-after` 记录拒绝时的 BAR1 寄存器值。
`nvidia-gsp` 遇到目标卡承载 GOP 时只检查启动输入，成功日志为 `stage=falcon-boot-inputs status=0`。

超时按阶段保留设备仍可能访问的 DMA 区域。发布 GSP 启动地址后，页表和消息队列保留。
宿主寄存器模型覆盖活动或不可读取的扫描头、Falcon DMA 超时、FRTS 地址异常、SEC2 拒绝
及正常 GSP 响应。

GSP 就绪后，驱动选择独立拷贝引擎，用 `C56F` GPFIFO、`C7B5` 拷贝类和 49 位 VER2
页表提交两批像素命令。像素读回检查 1024 个字，`nvidia-gsp` 随后释放测试通道。
`nvidia-open` 为 Ada 创建 `C9C0` 计算通道执行 SM89 像素程序，为 Ampere 创建 `C7C0` 通道执行
SM86 像素程序。计算通道与拷贝通道共用常驻表面。
一个 GPFIFO 条目启动由 QMD v3 串接的最多 128 项绘制，最后一项发布完成信号。
GPU 通过 2048 字的混合绘制自检后，驱动以相应架构的 GR/CE 名称注册，支持矩形、位图、
六种混色规则和桌面合成。计算通道无法启用且已完成资源回收时，拷贝像素自检通过的设备可注册 CE，
执行 RGBA 或 BGRA 的矩形和同格式位图。

直出使用拷贝引擎只读比对 GOP 的 128 个颜色字，通过后以同一批次把常驻表面的损伤区写入
原扫描缓冲。混合显卡机器通过拷贝引擎将损伤区传到承载 GOP 的显卡。两种模式的首批提交
均在一次回读中核对每个更新矩形的 RGB 抽样值，出现像素差异时触发 CPU 显示恢复。宿主测试覆盖 BAR1 改映射、
保留区异常、扫描头停止、固件拒绝及整帧与局部输出。两种架构的路径均待实体机验证。

使用 Clang 18 和 CUDA 12.8.93 的 `ptxas` 核对随源码保存的 SM86 和 SM89 指令。

```sh
for sm in 86 89; do
    python3 tools/gen_nvidia_pixels.py --clang clang++-18 --ptxas /path/to/ptxas --sm "$sm" --check
done
```

从 NVIDIA 570.190 源码运行官方提取工具后，将下列文件与 `ga102-gsp-570.190.bin` 放入固件输入目录。
[NVIDIA 固件提取工具](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/nouveau/extract-firmware-nouveau.py)

| 架构 | 提取目录 | 在固件输入目录使用的文件名 |
| --- | --- | --- |
| Ada | `nvidia/ad102/gsp` | `ad102-bootloader-570.190.bin` 和 `ad102-booter-load-570.190.bin` |
| Ampere | `nvidia/ga102/gsp` | `ga102-bootloader-570.190.bin` 和 `ga102-booter-load-570.190.bin` |

原文件名为 `bootloader-570.190.bin` 和 `booter_load-570.190.bin`。选择相应架构校验和部署。

```sh
python3 tools/prepare_nvidia_firmware.py --family ada /path/to/570.190 --system-root /path/to/test-root
python3 tools/prepare_nvidia_firmware.py --family ampere /path/to/570.190 --system-root /path/to/test-root
XJ380_NVIDIA_ADA_FIRMWARE_DIR=/path/to/570.190 \
XJ380_NVIDIA_AMPERE_FIRMWARE_DIR=/path/to/570.190 \
    python3 -m unittest discover -s tests -p test_nvidia_gsp.py
```

## Turing 引导、绘制与输出

TITAN RTX、GeForce RTX 20 和 GTX 16 的候选设备以 R570.190 PCI 表为准。
`PMC_BOOT_42` 区分 TU102/TU104/TU106 与 TU116/TU117，并选择对应的 GSP 签名和 SEC2 Booter。
驱动读取本卡 VBIOS 的 FWSEC v2，用 Falcon 加载器建立 FRTS，再执行带生产签名的 SEC2 Booter。
GSP 的原始固件长度写入 WPR 元数据。末页按 DMA 页对齐并补零。Turing 显存容量从
`PFB_PRI_MMU_LOCAL_MEMORY_RANGE` 计算。[R570.190 Turing 引导实现](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/src/nvidia/src/kernel/gpu/gsp/arch/turing/kernel_gsp_tu102.c)

Turing 使用 `C46F` GPFIFO、`C5B5` 拷贝和 `C5C0` 计算通道。SM75 程序通过 QMD v2.2 批量执行
矩形、位图和混色命令，最后一个描述符在发出完成信号前执行 `FE_SYSMEMBAR`。
后续拷贝引擎从同一常驻表面读取像素。
[NVIDIA QMD v2.2 释放屏障](https://github.com/NVIDIA/open-gpu-doc/blob/9fdf5c4062007929d9f4e6cbad9c9771fe61b880/classes/compute/clc3c0qmd.h#L112-L121)
直出和混合显卡路径分别核对首帧和损伤区像素。宿主模型检查两组固件选择、超时后的 DMA
所有权、像素和显示接管。实际 GPU 提交及显示时序需在 Turing 实体机验证。

从 [NVIDIA R570.190 驱动包](https://download.nvidia.com/XFree86/Linux-x86_64/570.190/) 提取
`gsp_tu10x.bin`，命名为 `tu102-gsp-570.190.bin`。用 [NVIDIA 固件提取工具](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.190/nouveau/extract-firmware-nouveau.py)
生成 `nvidia/tu102/gsp` 下的 `bootloader-570.190.bin` 和 `booter_load-570.190.bin`，以及
`nvidia/tu116/gsp` 下的 `booter_load-570.190.bin`。文件名分别加上芯片前缀，Booter 文件名使用
`booter-load`。通用加载器 `tu102-sec2-loader-570.190.bin` 取自 R570.190
`g_bindata_ksec2GetBinArchiveBlUcode_TU102.c` 内对应的 768 字节镜像。部署工具校验五份文件的
长度与 SHA-256。

```sh
python3 tools/prepare_nvidia_firmware.py --family turing /path/to/570.190 --system-root /path/to/test-root
XJ380_NVIDIA_TURING_FIRMWARE_DIR=/path/to/570.190 \
    python3 -m unittest discover -s tests -p test_nvidia_gsp.py
python3 tools/gen_nvidia_pixels.py --clang clang++-18 --ptxas /path/to/ptxas --sm 75 --check
```

## 本地验证

用 `tools/prepare_nvidia_firmware.py` 校验三份 `570.190` 签名固件的长度和 SHA-256。
可传入 `--system-root`，把验证后的文件放入测试根的 `/system/firmware/nvidia/`。
签名固件按各自许可提供，本仓库保存协议实现与出处。MIT 文件的出处和许可见
`kmod/gpu/nvidia/NOTICE`。

宿主测试使用 `ga102-gsp-570.190.bin`、`gb202-bootloader-570.190.bin` 和
`gb202-fmc-570.190.bin`。[签名固件测试输入来源](https://github.com/tinygrad/open-gpu-kernel-modules/releases/tag/firmware-570.190)

```sh
python3 tools/prepare_nvidia_firmware.py /path/to/570.190
XJ380_NVIDIA_FIRMWARE_DIR=/path/to/570.190 \
    python3 -m unittest discover -s tests -p test_nvidia_gsp.py
```

宿主模型解析生产代码生成的 GSP RPC、页表和 GPU 命令，验证 936 字节启动请求、
五种 Blackwell 芯片和 PCI 身份变化的处理，并覆盖图形上下文建立、GSP 拒绝、页目录冲突、
错误像素和超时后的迟到完成信号。
测试还通过生产 G2D 接口验证最大 128 条命令的一次提交、跨页显存、设备表面复用、
局部上传、普通桌面帧像素读回、环形队列回卷和超时后禁止过早释放 DMA。显示测试覆盖带行尾
填充的整帧、两个不相邻的损伤区、跨页复制、GOP 读回不一致时拒绝绑定以及晚到的显示完成信号。

窗口绘制回归从生产 Paint 录制器提交填充、位图与混色，再由生产合成器把常驻图层合成到
设备表面并交给 NVIDIA 显示输出。宿主模型覆盖 Blackwell、Ada、Ampere 与 Turing，
验证直出、混合输出、RGBA/BGRA、局部发布与窗口尺寸变化。测试会重新合成较早帧来核对
常驻图层的内容版本，并检查窗口图层只在明确的 CPU 访问时读回。

NVIDIA 显示注册成功后，CPU 底图上的首个合格局部 Paint 可以只上传待发布矩形，
在显存完成填充、位图和混色。矩形外继续取用已提交的 CPU 像素。下一次 Paint 将旧矩形
和其周围的 CPU 像素合成到常驻窗口表面。缩小时按实际相交范围裁切旧矩形，扩大窗口时
由 CPU 底图提供新露出的区域。

NVIDIA 将跨越 128 条设备队列容量的绘制命令保留到 EndPaint，再按最终损伤区裁切。
设备按顺序分批写入同一张私有显存表面，全部完成后才发布。录制区达到内存上限时走原有
检查点路径。后续批次被拒绝时，从原有底图重放事务。设备故障导致底图无法读取时，
提交返回错误。`gpu paint: resident` 的 `batches` 字段记录实际提交次数。

每批按最终损伤区裁切后，同格式、同透明度模式的小位图可以共用一次上传。等高位图横向
拼接，等宽位图纵向拼接，上传范围不含填充像素。绘制仍按原顺序执行，原始位图快照保留
到事务结束，供 CPU 重放使用。每批拼接缓冲合计至多 256 KiB，分配失败时剩余位图沿用
独立上传。

像素测试将宿主执行的设备像素函数与生产 CPU 渲染器逐像素比较。用例覆盖 RGBA 和
BGRA 的四种源、目标格式组合，以及每种模式下全部 65,536 对源、目标透明度。
宿主还核对 QMD 链、常量地址与末尾信号量的编码。复编设备指令可使用 Clang 18
与 CUDA 12.8 的 `ptxas`。

```sh
python3 tools/gen_nvidia_pixels.py --check --clang /path/to/clang++ --ptxas /path/to/ptxas
```

在隔离测试根将 `/config/graphics/backend.conf` 写为 `nvidia-gsp` 或 `nvidia-open`。
任务只处理单个匹配的 NVIDIA 设备。完整 `nvidia-gsp` 拷贝探测需要由另一块显卡承载 GOP。
BAR 缺失、WPR2 已启用或 FSP 应答队列有遗留消息时，启动探测退出。诊断带 PCI 地址、阶段和返回码，写入
`/var/log/xj380/serial-current.log` 和 `/var/log/xj380/graphics-current.log`。
驱动在访问 GPU 寄存器前核对当前 PCI BAR 地址。若混合显卡上的 NVIDIA 设备处于 D0 且
内存译码关闭，核对通过后启用译码。BAR 地址变化会记为 `stage=pci-bar-identity`。

当另一块显卡承载 GOP 时，GSP 启动任务可将仍可访问配置空间的 D3hot 独显唤醒到 D0。
驱动暂时关闭 PCI 总线主控，在电源切换后等待 10 ms，再核对电源状态、
设备 ID 和 BAR。唤醒会触发内部复位的设备还会在关闭内存及 I/O 解码期间恢复原 BAR 寄存器，
并核对包括 64 位地址高半部在内的全部六个配置字。读回通过后才恢复解码并访问 GPU 寄存器。
恢复失败时保持解码及总线主控关闭。交出固件 DMA 所有权前若中止，会尝试恢复 D3hot，
确认电源状态及 BAR 后才恢复原命令字。固件已经接管的设备保持 D0。板载断电状态需要平台电源控制。
通过 D3hot 唤醒并完成初始化时会记录 `pci-d3hot status=0` 或 `falcon-pci-d3hot status=0`，
其中 `detail=0x1` 表示经过内部复位并验证了 BAR 恢复。
[PCI-SIG D3hot 恢复时序](https://pcisig.com/PCIConventional/ECN/Firmware/ACPIAdditionsforFWLatencyOptimizations) ·
[PCI 电源管理和 BAR 恢复](https://learn.microsoft.com/en-us/windows-hardware/drivers/pci/pci-power-management-and-device-drivers)

FSP 安全启动等待窗口为 5 秒。
`gsp-target-mask` 记录 GSP 寄存器接入超时，`gsp-fmc-error` 的 `detail` 为 FMC 返回的错误码。
`gsp-priv-lockdown` 记录保护解除超时，`gsp-riscv-active` 记录引导版本发布后 RISC-V 未运行。
`stage=gsp-static-info status=0` 表示已经收到 GSP 返回的有效静态信息。
随后一行包含由 `PMC_BOOT_42` 识别的 `chip=GB2xx` 和固件报告的显存字节数。
直出模式的 `detail` 记录启动前后均在扫描的显示头位掩码。`scanout-head-before` 与
`scanout-head-after` 分别记录启动前无活动显示头和启动后原显示头停止的情况。
真机拷贝引擎通过时，日志会记录 `stage=copy-readback status=0` 以及
`completed_batches=2 verified_words=1024`。
计算自检通过时会记录 `stage=gr-readback status=0 detail=0x800`。
`nvidia-open` 注册成功时另有 `stage=driver-register status=0`。
`stage=scanout-console status=0 detail=0x80` 表示已核对控制台显存。
`display-register mode=console status=0` 表示可以由 NVIDIA 拷贝引擎更新扫描缓冲，
`mode=hybrid` 表示由当前承载屏幕的 GOP 显示。`stage=scanout-hybrid` 的 `detail`
记录了可用 DMA 中转区的字节数。在 `graphics-current.log` 中，
`first-present ... stage=scanout-frame status=0` 表示直出或 GOP 首次输出的抽样颜色一致。
`regions` 为同批校验的矩形数量，`region` 为第一个矩形，`detail` 为整批颜色样本数。
`stage=scanout-frame-pixels` 的 `detail` 高 16 位为首处不匹配的行，低 16 位为列。
实际桌面合成另用 `gpu desktop: composition` 行中的 `device_commands` 和 `cpu_commands` 核对。
本阶段的结果来自宿主模型和 QEMU 启动测试，NVIDIA 实机执行待验证。
NVIDIA 的公开问题跟踪记录了一台 `10de:2d58` RTX 5070 Laptop 在 R570.190 下
返回 GSP 初始化错误，实机验证时应保留首次启动错误码。[NVIDIA 上游记录](https://github.com/NVIDIA/open-gpu-kernel-modules/issues/1332)

FSP 命令发布后，固件和队列所用的 DMA 页保留到本次开机结束。
命令发布前发生失败时释放本次分配，并恢复由探测任务启用的 PCI 总线主控状态。
通道的显存和 DMA 页在已提交的工作退休且 GSP 确认释放客户端后回收。
正常释放先解绑定实际计算通道，再释放模板上下文，最后释放拷贝通道持有的共享显存。
注册后的渲染器可以在超时后检查迟到的完成信号再请求 GSP 释放。探测阶段遇到未完成的工作，
或常驻渲染器始终收不到释放依据时，资源保留至本次开机结束。

若一帧超时后收到完成信号，且 GSP 确认释放旧通道，桌面先通过固件输出显示重建后的 CPU 帧。
随后可用同一 GSP 会话在后台重建 CE 和 GR 通道。任务重新核对 PCI 身份、电源状态和 BAR，
在处理完待办的固件事件后再次复核绑定。绑定仍匹配时才申请新通道，在私有显存中重新验证
像素，再登记显示输出。CPU 出屏使用启动时保存的固件绑定，重建通道期间仍可更新画面。
若重建失败且新通道仍在等完成信号或 RM 释放应答，显示线程继续尝试回收，确认回收后才
安排下一次重建。固件报告硬件故障、RPC 失去同步或仍有未确认的 DMA 时保留相应资源。
重新输出时再次记录首帧的像素检查。

关闭探测可删除配置，或将内容改回 `auto` 后重启。

## RTX 5060 Laptop 首轮实机验收

| 系列 | R570.190 路径和设备程序 | 截至 2026-12-03 的验证 |
| --- | --- | --- |
| Turing | FWSEC、SEC2，VER2，C46F / C5B5 / C5C0，QMD 2.2，SM75 | 签名输入、复编、启动和绘制出屏模型通过。实体板卡和 XJ380 日志待采。 |
| Ampere | FWSEC、SEC2，VER2，C56F / C7B5 / C7C0，QMD 3.0，SM86 | 签名输入、复编、启动和绘制出屏模型通过。实体板卡和 XJ380 日志待采。 |
| Ada | EEPROM 交接、FWSEC、SEC2，VER2，C56F / C7B5 / C9C0，QMD 3.0，SM89 | 签名输入、复编、启动和绘制出屏模型通过。实体板卡和 XJ380 日志待采。 |
| Blackwell | FSP COT、FMC，VER3，CA6F / CAB5 / CEC0，QMD 5.0，SM120 | 签名输入、复编、启动和绘制出屏模型通过。RTX 5060 Laptop `10de:2d59` 的 SM120 程序通过 WSL CUDA 逐像素比对。XJ380 裸机 GSP、RM、CE、GR 和出屏待采。 |

旧三族常量区的参数指针在 `0x160`，Blackwell 在 `0x380`。首次连接新板卡应记录 PCI ID、
BDF 和驱动识别的芯片型号，并使用各自的签名输入和模型路径。共用显存的 CE、GR 仍各自使用
自己的页表及栅栏。记录发布后访问该显存的最后一条命令，以及 RM 确认注销的顺序。

使用基础镜像 `XJ380-RTX5060-NVIDIA-Open-R570.img` 建立的双 FAT32 U 盘。在 Windows 解压配套
增量包，执行 `Update.cmd -Kernel` 并选择 `nvidia-open`。正常启动后，打开文件管理器和 GFXPERF。
等默认全屏用例结束，静止鼠标按一次 `G`，记录结果。单独观察全屏重绘、仅移动指针、拖窗和 UAC
遮罩，并标注用的是触摸板、小红点还是 USB 鼠标。记录实际可见的首帧和损伤刷新，以及内屏、外屏、
分辨率和刷新率。若改变了连接或显示模式，记录变化发生在哪个动作之后和屏幕如何恢复。

正常关机后运行 `Collect.cmd`，保留同一次启动的两个 `*-current.log`、采集记录和屏幕观察。
若启动停在某一步，保留已经写出的日志和最后可见的错误。用包内 `verify_native_gpu.py` 核对内核、
模块、启动标识和 GFXPERF 会话。如需回退，在同一解压目录运行 `Rollback.cmd -Kernel`。

- `gop-mode` 记录物理基址、宽高和行跨度。`gop-owner` 记录能完整覆盖 GOP 的设备 BDF、PCI ID
  和 BAR。用这两行判断本次由哪块显卡出屏。
- `pci-bars` 与 `pci-state` 给出枚举时的 BAR 和启动前后的配置空间读数。
  `pmcsr_offset=0` 表示未取得 PMCSR，配置空间全一时记录原值，板载断电需进一步核对平台证据。
- 用 `gsp-static-info`、`copy-readback`、`gr-readback`、`display-register` 和 `first-present`
  定位启动与首帧。启动失败时保留阶段的 `detail`、`file` 和 `dma`。
- 每次登记后的首次整帧与损伤提交按实际出屏方式记录 `scanout-transfer`。`ce_batches` 和
  `ce_bytes` 是输出用的拷贝批次数和字节，`staging_bytes` 是混合输出中转容量。
  `present_us` 从编码计至 CE 完成及 GOP 写入结束，首帧校验的额外读回另计。
  `FRAME_TIME` 的 `compose_publish_us` 和 `present_observed_us` 记录桌面合成阶段及出屏观察时间。
