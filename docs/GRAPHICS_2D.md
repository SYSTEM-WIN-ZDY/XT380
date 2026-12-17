# 统一 2D 绘制层：Surface、CPU 后端与执行同步框架

## 当前实现范围

阶段一提供内核常驻的 Surface 管理、同步 CPU 后端和矩形/复制/混色接口；
阶段二加入受管理资源的命令队列、Fence、依赖、CPU/设备同步、取消和故障恢复。
现有 XAPI、窗口句柄、绘图事务、图层层级、脏区域队列、截图权限和显示模式保持原有边界。
调用方无需初始化显卡或选择渲染设备；没有驱动时，全部已接入工作由 CPU 完成。

目前可以注册符合 ABI 2 或 ABI 3 的设备后端，由受管理命令按具体能力选用设备或 CPU。
ABI 3 增加有界设备 Surface 常驻缓存和独立的整帧提交接口；已有提交保持逐命令取消规则。
可选显示扩展将常驻渲染结果复制到驱动持有的扫描缓冲，并将显示副本的生命周期与缓存解耦。
现有窗口借用视图继续同步执行。第三阶段已实现硬件平台、VirtIO/VirGL 与 VMware DX/MOB 后端，
两者的精确混色、常驻资源、原生批次和扫描输出已通过独立设备探针；VirtIO/VirGL 还通过了
普通登录、窗口拖动/缩放、截图、15 次文件管理器启动及 CPU/GPU 实际画面的精确对照。
VMware 桌面接管继续验收；Intel Haswell 和 Skylake 已有不同代际的 BLT 后端，Skylake
首批仅支持 8086:1916，使用经过校验的现有固件 primary plane 输出但不执行 modeset；混色和 Intel 实机验收仍待完成；
三个生产显卡后端及桌面显示接管的实现边界、接口和验收要求见 [GPU 文档](GRAPHICS_GPU.md)。
模拟设备仅验证执行协议；真实设备探针与桌面硬件加速分别验收。

## 源文件和构建归属

| 文件 | 职责 |
| --- | --- |
| `include/graphics/accel2d.h` | C 绘图接口、图像描述、借用视图和受管理 Surface |
| `include/graphics/accel2d_queue.h` | 受管理命令、提交、Fence、等待、取消和统计 |
| `include/graphics/accel2d_driver.h` | ABI 2 驱动函数表、私有设备存储和设备 Fence |
| `include/graphics/accel2d_driver3.h` | ABI 3 持久资源缓存、原生批次与设备统计 |
| `include/graphics/accel2d_display.h` | 可选显示接口、FIFO 排队显示、同步消费与能力快照 |
| `include/graphics/gpu_platform.h` | 显卡模块共用的 PCI/MMIO/DMA 边界 |
| `kernel/graphics2d/surface.cpp` | 布局校验、系统内存 Surface、引用和 CPU 访问租约 |
| `kernel/graphics2d/cpu.cpp` | 裁剪、矩形填充、格式转换、复制和各混色规则 |
| `kernel/graphics2d/driver.cpp` | 驱动 ABI、完整回调表和执行上下文检查 |
| `kernel/graphics2d/execution.cpp` | 有界 FIFO、生命周期、能力分派、传输和恢复状态机 |
| `kernel/graphics2d/platform.cpp` | IRQ 保存元数据锁、内核工作线程、时钟与睡眠 |
| `kernel/graphics2d/exports.cpp` | 核心向图形模块导出同一套 C 符号 |
| `OpenXJ380/kernel/gpu_platform.cpp` | PCI 枚举、UC 映射、DMA 分配与硬件接口导出 |
| `tools/kernel_provider.json` | 将七个核心源文件纳入 `local_overrides` |

当前产品图形代码通过 `tools/gen_ninja.py` 构建为 `out/graphics.sys`，早期绘图的部分代码还会
单独链接进 `out/kernel.krl`。2D 核心只编入核心内核；模块通过导出符号调用它，避免产生两份
Surface 状态或依赖模块加载顺序。同步借用接口不要求调度器、GUI、VFS 或图形模块已经启动；
队列、驱动注册和阻塞等待要求普通任务上下文、IF=1 且本 CPU 允许调度。

`malloc/free` 用于 Surface、批次私有存储及设备回读暂存，继续经过核心已有的 IRQ 保存包装器。
本次不增加依赖库，不改变分配器链接包装标志，也不修改 OpenXJ380 子模块。

## 图像、存储与访问

### 图像描述

`G2DSurfaceDesc` 指定宽高、**字节**步长、像素格式和 Alpha 模式。
宽高必须在 `1..INT32_MAX`；步长至少为 `width * 4`，全部大小及地址范围均检查溢出。

| 属性 | 语义 |
| --- | --- |
| `G2D_RGBA8888` | 内存地址递增方向为 R、G、B、A，不是整数常量的书写顺序 |
| `G2D_BGRA8888` | 内存地址递增方向为 B、G、R、A |
| `G2D_ALPHA_STRAIGHT` | 未预乘颜色分量，Alpha 是独立的 0..255 值 |
| `G2D_ALPHA_OPAQUE` | 描述不使用 Alpha 的目标，例如 GOP；第四字节仍由指定复制/填充模式控制 |

CPU 填充和复制支持两种格式，格式不同时交换红蓝通道。混色目前要求源目标均为
`G2D_ALPHA_STRAIGHT`；其他 Alpha 表示返回 `G2D_UNSUPPORTED`，不会暗中转换。
颜色计算使用现有编码后的 8 位分量；不进行线性色彩空间转换、预乘转换或颜色管理。

### 借用视图 `G2DSurfaceView`

`g2d_surface_wrap()` 对已有存储建立带容量、步长和访问权限的视图。
最低容量为 `(height - 1) * stride_bytes + width * 4`；不要求最后一行之后也存在填充字节。
失败时输出视图清零。`g2d_view_init_packed()` 是紧密排列、直通 Alpha 图像的便捷入口。

视图不分配内存、不取得引用、不取得 GUI 锁。调用者负责保证实际容量、地址可访问性和整个
同步调用期间的存储寿命；描述中的容量不是对任意指针的内存安全证明。不能直接传入用户态指针。
必须先通过现有 XAPI 的权限、地址复制和窗口生命周期检查。

所有绘图入口均校验描述、容量和访问权限，再开始写入。只读视图不能作为写入目标；
混色目标要求 READ_WRITE。视图支持非对齐地址和行间填充，操作不会改动区域外或行间字节。

**视图只适用于同步调用，不能排入 GPU 队列。** 当前的窗口 backing buffer、私有合成快照、
图片解码结果和 GOP 映射均使用视图接入，所以不改变其分配方式或结构 ABI。
窗口、图片和 SVG 的其他直接像素访问暂时仍是 CPU 路径。

### 受管理对象 `G2DSurface`

`g2d_surface_create()` 创建引用计数对象，分配 `stride_bytes * height` 字节，并将包括填充区的
所有字节清零。成功返回一个拥有的引用；分配失败会回收已完成的分配并将输出置空。
描述创建后不可修改，可通过 `g2d_surface_describe()` 查询。

`g2d_surface_retain/release()` 管理拥有的引用。调用者不得复制裸指针代替取得引用，也不得在
自身没有有效引用时与最后一次 release 并发访问对象。最后一次 release 可以释放内存，必须在
允许分配器调用的上下文执行，不能放进 sheet/dock 元数据自旋锁区间。

`g2d_cpu_begin()` 获得 CPU 访问租约：

- READ 租约可以并存。
- WRITE 或 READ_WRITE 租约独占，不能与读者或其他写者并存。
- 竞争返回 `G2D_BUSY`，不会等待、休眠或改变调度器状态。
- 已入队批次占用的表面不能映射，即使该批次只读该表面。`g2d_cpu_wait_begin()` 可在锁外等待。
- map 必须预先清零；一个活动 map 不能再次 begin，不能复制后分别 end。
- 每个活动 map 保持一个额外引用，因此调用者可以在 begin 成功后释放原来的拥有引用。

`g2d_cpu_end()` 撤销租约并释放该引用。写租约提交非空 dirty 矩形时将内容版本增加一次；
`dirty == NULL` 表示整个表面写过，空矩形表示没有内容变化。dirty 必须完全在表面内部，
非法 dirty 返回 `G2D_INVALID` 并保留活动租约，调用者应修正后重试。
READ 租约 end 不发布写入。map 成功 end 后清零，之后不能使用原来的像素地址或视图。

内容版本表示受管理对象通过 map 或已执行命令发布的变化，初值为 1。它不等同于 sheet 的几何 generation
或 backing buffer generation，也不会跟踪旧代码对借用像素的直接写入。
CPU 副本始终是已提交内容的权威副本。阶段二的设备副本只在单个批次内缓存，版本变化时整表上传，
每条设备命令完成后回读裁剪后的目标区域。dirty 暂时只决定是否发布版本；没有跨批次设备缓存
或脏区域上传优化，不能将版本号误作 DMA 已完成的证明。

借用视图仍由调用方已有的串行化机制保护；不能因为存在 managed map API，就认为旧窗口
像素已经自动获得了并发保护。视图的复制也不延长 map 或像素的寿命。

## 绘制接口与精确像素契约

### 坐标与裁剪

`G2DRect` 使用有符号起点和无符号宽高，表示 `[x, x + width) × [y, y + height)`。
内部使用 64 位中间坐标，避免 `INT_MIN` 取负、起点加长度等有符号溢出。
空区域或裁剪后完全不可见的操作成功返回且不写像素。

- 填充的 rect 位于目标坐标系。
- 复制/混色的 rect 位于源坐标系，`dst_x/dst_y` 指向该区域原点对应的目标位置。
- 源和目标分别裁剪，裁去源左边或上边时同步移动目标位置，反之亦然。
- 不包含缩放；一个源像素对应一个目标像素。

### 操作与模式

`g2d_fill_rect()` 原样写入颜色的四个字节，不执行混色。旧 `draw_rect()` 的右下端点是包含的，
适配层保留交换端点、裁剪和 `+1` 换算；旧 GOP `rect()` 保持不包含右下端点、不交换端点，
且第四字节写 0。

`g2d_blit()` 支持：

| 模式 | 像素规则 |
| --- | --- |
| `G2D_COPY_RGBA` | 原样复制四个通道，格式不同时只交换红蓝 |
| `G2D_COPY_ALPHA_TEST` | 仅复制 `source.a > alpha_threshold` 的像素，保留其原 Alpha |
| `G2D_COPY_RGB_ZERO_ALPHA` | 复制颜色，将第四字节置 0，保留旧 BGR GOP 输出行为 |

旧 `copy_buffer_by_id_without_alpha()` 的阈值为 **10**，不是标准 Alpha 混色，也不是把 Alpha 置 255。

`g2d_composite()` 的模式不能互相替换：

| 模式 | 精确规则 |
| --- | --- |
| `G2D_BLEND_LEGACY_SHEET` | 源 A=0 不写；A=255 完整覆盖 RGBA；其余 RGB 为 `(src * A + dst * (255-A)) >> 8`，保持目标 A |
| `G2D_BLEND_LEGACY_PEEK` | 无论 A 是否为 0 或 255，都执行上述 `>>8`，保持目标 A；不使用端点快捷路径 |
| `G2D_BLEND_LEGACY_COVERAGE` | 使用整数 `LCD_AlphaBlend(src, dst, src.a)`，保留第二次 Alpha 相乘 |
| `G2D_BLEND_SOURCE_OVER` | 直通 Alpha 的整数 source-over，使用相同的整数参考函数和 coverage=255 |

`g2d_blend_coverage(fg, bg, coverage)` 是字体兼容参考函数：

```text
a   = (fg.a * coverage + 127) / 255
inv = 255 - a
oa  = a + (bg.a * inv + 127) / 255
out.channel = (fg.channel * a + bg.channel * bg.a * inv / 255 + oa / 2) / oa
out.a = oa
```

函数保留原实现的所有整数除法位置、端点处理和转 uint8 行为，不增加钳位或重新安排取整。
因此 `LEGACY_COVERAGE` 中 `a = (src.a * src.a + 127) / 255`，不能改成一次 Alpha 相乘。
新增 `SOURCE_OVER` 是有明确量化规则的独立模式，不会自动替换旧调用。

旧图形模块同时包含字体文件里的整数 `LCD_AlphaBlend` 和图片文件里的浮点同名定义。
生成器对源文件排序，字体对象在前，`-z,muldefs` 选择整数实现；实际参考模块的机器码也确认
图片调用该整数符号。本次字体兼容入口委托 `g2d_blend_coverage()`，去掉图片中的重复定义。
图片仍保留原有 stb 缩放滤波（即使源目标尺寸相同），验证时应比较滤波后的旧版输出，不能
把 PNG 原始字节直接当作图片混色输入的黄金值。

### 重叠与拒绝语义

同格式、同步长的位图复制支持重叠，按源像素在操作开始时的内容执行：必要时从下到上、
从右到左复制，行内使用重叠安全操作。格式转换或步长不同时的重叠复制，以及任何重叠混色，
返回 `G2D_UNSUPPORTED`。区域地址跨度包含行间空隙，重叠判断允许保守拒绝。
没有隐式临时图像分配；需要这类操作的调用者应先取得独立源快照。

`g2d_query_cpu()` 对具体操作进行无副作用预检；`g2d_execute()` 在任何像素写入前完成相同校验。
不支持或非法的操作不会部分执行。调用者必须保证预检与执行期间视图和存储描述没有并发变化。
便捷函数最终都进入同一个执行入口。本阶段没有隐式硬件切换或异步副作用。

## 现有路径的接入

| 调用位置 | 统一接口 | 保留行为 |
| --- | --- | --- |
| `graphics/draw.cpp::rect` | `g2d_fill_rect` | GOP 步长、RGB/BGR、半开边界、第四字节为 0 |
| `graphics/draw_sheet.cpp::draw_rect` | `g2d_fill_rect` | 端点交换、闭区间、原 RGBA 覆盖 |
| `graphics/sheet.cpp::copy_buffer_by_id` | `g2d_blit` | 原源行跨度、目标裁剪、RGBA 复制 |
| `copy_buffer_by_id_without_alpha` | `g2d_blit` | A > 10 的条件复制 |
| `copy_buffer_blend_by_id` | `g2d_composite` | legacy coverage、透明/不透明端点 |
| `graphics/image/image.cpp` 图片绘制 | `g2d_blit/composite` | 解码和缩放不变，裁剪和原混色规则不变 |
| `font/ttf/ttf.cpp::LCD_AlphaBlend` | `g2d_blend_coverage` | 任意 glyph coverage 的逐字节结果 |
| 图层合成 | `g2d_fill_rect/composite` | 清空脏区域，再按既有 z-order 合成私有像素快照 |
| FoxLand Peek | `g2d_composite` 的 Peek 模式 | 原 side-band mask、固定图层规则及无端点优化的公式 |
| 合成结果输出 | `g2d_blit` | RGB GOP 复制 RGBA，BGR GOP 交换红蓝且第四字节为 0 |

sheet 列表快照、generation 校验、分块像素复制和 flush gate 保持原样。
只有解除元数据锁并捕获完整私有快照后，才调用新渲染入口。
Peek mask 的生成属于 UI 策略，仍由合成器维护；连续标记区间通过统一接口混色。
Dock 高亮仍在原图层 z-order 合入私有快照，显示提交和串口覆盖层的顺序不变。

BeginPaint/EndPaint 保留私有绘制和原子发布规则，`SHEET`、`WINDOWLS` 及用户态 ABI 不变。
设备支持时，矩形填充、RGB/RGBA 位图复制和透明混色按调用顺序合批；提交完成的客户端图像
留在设备上，供下一次 Paint 和桌面合成复用。局部提交只替换声明的脏区。文字、控件和
直接读像素等 CPU 操作继续使用现有接口，按需恢复像素。截图读取已完成的画面，必要时
从设备回读。调用者仍用现有 refresh/dirty API 决定何时更新屏幕。

桌面可以在完整 Paint 里保存静态场景，随后按图标的旧、新占用区域，从同一份显存
快照恢复像素。只有整客户区成功提交才替换快照，取消和失败保留上一次的版本。
壁纸与静态图层分开保存。高亮区域从壁纸快照复制 RGB 并置为不透明，再进行
source-over 混色，透明壁纸上的像素也遵守原高亮公式。拖拽开始和结束时用保留
原 alpha 的全幅复制重建静态场景。壁纸和静态快照可以作为同一批提交的两个来源。
原生桌面 Paint 会保留匹配的图标位图和高亮遮罩。有效像素、尺寸、格式及 alpha 模式
全部一致时，下一批可直接使用原有设备图像。改变像素则为新内容建立快照。
每个窗口最多记录 16 个此类位图，每份最多 128 KiB，所有窗口共用 8 MiB 的快照预算。
设备缓存可以回收有 CPU 副本的位图，后续需要时会重新上传。缓存随 Paint 窗口销毁。
局部提交中的设备命令会记录裁剪后的写入区域。复用退役显存表面时，只复制上一轮写过的
区域，再执行新的绘制命令。原生桌面将同一次提交中的多个区域一并排进合成队列。
相距较远的旧、新图标位置各自更新，两个区域之间的像素保留在原有场景中。
没有可复用表面时，仍用当前完整画面初始化下一张表面。CPU 回退和全量刷新使用原有流程。
当前在启用显存 Paint 且支持不透明复制的 NVIDIA Open、Gen9.5 和 Vega10 后端使用这个路径。
每层允许一个已提交版本和一个待提交版本，每份快照预算为 16 MiB。
超出预算或设备拒绝捕获时，桌面从有效绘制结果构建 CPU 缓存。取消绘制时保留已提交版本。

## 使用示例

```cpp
#include <graphics/accel2d.h>

G2DSurfaceDesc desc = {640, 480, 640 * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
G2DSurface *surface = nullptr;
if (g2d_surface_create(&desc, &surface) == G2D_OK)
{
    G2DSurfaceMap map = {};
    if (g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &map) == G2D_OK)
    {
        G2DRect area = {10, 20, 100, 50};
        g2d_fill_rect(&map.view, &area, {30, 80, 160, 255});
        g2d_cpu_end(&map, &area);
    }
    g2d_surface_release(surface);
}
```

旧窗口接入可以使用栈上的 borrowed view，不需要给每次绘图创建受管理对象。
实际缓冲区容量由现有窗口分配路径保证；这种借用不注册设备、也不使已有裸指针异步化。

## 阶段二：提交、执行与同步

### 命令和所有权

`G2DCommand` 的坐标、模式和颜色规则与同步接口相同，源目标改为拥有有效引用的
`G2DSurface *`，并设置 `struct_size = sizeof(G2DCommand)`。填充要求 src 为 NULL。
提交前逐条运行 CPU 语义预检，因此每个已接受操作都有精确的 CPU 回退实现；仅设备支持的
新格式或新操作应先补充 CPU 参考实现。本阶段不接受借用视图、用户指针或数值窗口 ID。

`g2d_submit()` 在锁外复制命令、取得每个唯一表面和依赖 Fence 的引用，随后在短元数据锁内
整体预约所有表面并发布批次。任何表面有活动 CPU map 时返回 BUSY，撤回已取得的预约。
非法命令、内存不足、依赖参数错误及队列满均不修改像素，completion 输出置空。
成功只表示已接收，返回一个调用者拥有的 Fence 引用；调用者可以立即销毁命令数组，
释放自己的源表面及依赖引用。队列仍持有全部执行资源。释放 Fence 不等同于取消。

全局最多 **64 个批次**，每批最多 **128 条命令**、**16 个依赖**。容量包含运行中和隔离中的批次，
满时返回 BUSY，调用者在允许调度的上下文重试。单批表面/暂存尺寸仍受可分配内存约束，
NO_MEMORY 不会改为无界等待。成功完成后立即归还资源；保留已完成 Fence 只保留小型状态对象。

依赖只能来自此前成功提交且仍持有引用的 Fence。由此形成向前依赖，不能构造环。
任一依赖失败时，整个依赖批次以 `G2D_DEPENDENCY_FAILED` 结束，零条命令执行。
本阶段由一个执行者按全局 FIFO 串行处理所有批次，隐式保持跨批次的读写次序，
独立表面也不会并行执行。CPU 映射被同一表面的所有已入队访问排斥，策略比最小读写屏障更保守。

### 工作线程与锁

首次安全提交或注册时，`g2d_runtime_start()` 发布一个内核常驻工作线程。
启动失败返回 NO_MEMORY；并发启动尚未完成返回 BUSY，可重试。每个服务步骤处理一条 CPU 命令、
一次设备派发、一次完成轮询或一次恢复动作，然后归还执行权；工作线程以 1ms 睡眠间隔服务。
这里的步骤数有界，不保证图像大小或驱动回调的运行时间有界；驱动回调必须及时返回，不能在回调中
等待本队列的 Fence。IRQ 不直接执行回调或绘图。

元数据自旋锁只保护 FIFO 链接、容量和表面预约计数。内存分配、释放、大块复制、CPU 绘制、
驱动回调、时钟读取及休眠全部在锁外执行。另一个原子执行门只允许一个服务者或注册操作进入，
竞争返回 BUSY，不在持锁状态自旋等待。驱动递归调用 service/unregister 也返回 BUSY。

`g2d_service()` 在正式内核中只允许常驻 2D worker 执行设备回调；普通任务返回 `G2D_BUSY`，
其 fence 等待依靠 worker 推进。这样等待者退出不会遗留设备回调或执行权。确定性测试由平台适配器
显式授权测试线程作为 worker。驱动注册、缓存回收和旧同步显示入口仍由常驻设备管理任务调用。
它不是 IRQ 接口。`g2d_fence_wait()` 与 `g2d_cpu_wait_begin()` 在锁外检查完成状态并睡眠，等待工作线程推进。
调用者必须保持自己的 Fence/Surface 引用，等待时不能持有该任务需要的 CPU map 或驱动私有锁。
不可在 sheet/dock 自旋锁、关闭 IF、禁调度或启动前的 `dlmain` 中提交/注册/阻塞等待；
这些入口返回 `G2D_BAD_CONTEXT`。`dlmain` 需要接入时应只发布独立工作线程，待普通调度开始后调用。

### Fence、等待与取消

`G2DFence` 是不透明的引用计数句柄。`poll()` 返回 PENDING 或终态；`info()` 提供序号、
已完成命令数、CPU/设备计数、取消标记及设备故障原因。运行中的多个 info 字段是近似快照，
终态发布使用 release/acquire，完成后的像素可见。Fence 完成只解除本批预约，后续批次仍可能占用表面。

等待超时单位为纳秒，按调用时刻计算；0 为非阻塞轮询。返回 TIMED_OUT 只表示本次等待结束，
后台工作和引用仍存在，不会自动取消。设备错误恢复成功的 Fence 可返回 OK，同时
`device_status` 记录 DEVICE_LOST/TIMED_OUT；调用者可通过统计区分回退和设备执行。

取消在命令边界生效，已完成前缀不会回滚。排队批次取消可直接结束；设备命令在飞行时
先等待其完成并提交当前命令，然后取消后续命令。如果该命令恰为最后一条，正常完成可以先于取消。
设备超时后若取消已经请求，确认设备停止后丢弃未提交的当前命令，Fence 返回 CANCELLED。
取消返回 OK 表示请求已发布，不保证 Fence 最终一定为 CANCELLED。

队列不保留 PCB/TCB 或提交者栈地址，因此提交者离开不会使已接受工作悬空。本阶段仍是内核/模块
API，没有用户句柄表和进程退出钩子；未来提供用户接口时，必须增加权限校验、用户数据复制、
退出时取消和句柄引用清理，不能把这里的裸指针直接作为用户 ABI。

### 设备数据一致性与恢复

```mermaid
stateDiagram-v2
    QUEUED --> RUNNING: 依赖成功
    QUEUED --> COMPLETE: 取消 / 依赖失败
    RUNNING --> RUNNING: CPU 命令发布
    RUNNING --> DEVICE_PENDING: 上传并接受命令
    DEVICE_PENDING --> RUNNING: 完成 + 暂存回读 + CPU 发布
    DEVICE_PENDING --> QUIESCING: 错误 / 1 秒超时
    QUIESCING --> QUIESCING: 无法证明设备停止，保留资源
    QUIESCING --> RUNNING: 停止成功，CPU 重放当前命令
    QUIESCING --> COMPLETE: 停止成功且已取消
    RUNNING --> COMPLETE: 全部完成 / 边界取消
```

每批独立建立设备对象；相同表面在本批内去重，按 CPU 内容版本判断是否需要整表重新上传。
设备提交使用设备私有对象，不能直接写 CPU 权威副本。派发前分配目标裁剪区域的紧密暂存缓冲；
设备完成后先回读到暂存，只有回读完全成功才复制进 CPU 目标并发布新版本。
回读失败即使写了半个暂存缓冲，也不会污染 CPU 目标。空区域直接走无写入的 CPU 成功路径。

设备 `submit` 拒绝时按契约未接受任何工作，直接 CPU 回退；已经提交的命令则由
`poll_fence` 和 **1 秒**设备超时监督。错误或超时立即停用此后端，进入 QUIESCING。
`quiesce` 成功之后才回收设备对象，用尚未改变的 CPU 副本仅重放当前命令一次。
已完成前缀保持原样，避免在部分写入结果上重复 Alpha 混色。

`quiesce` 失败时仍为 PENDING/QUIESCING，每 10ms 以后重试一次，保持所有对象、回调和 Surface
预约，禁止提前释放潜在 DMA 资源。它保守阻塞后续 FIFO，队列容量提供背压；等待者可以超时，
但超时不会解除隔离。若硬件永远无法停下，资源保持到重启，不虚构安全回退。
恢复成功后，驱动仍禁用，后续批次走 CPU；显式注销并重新注册才建立新的设备代次。

## GPU 驱动 ABI 2

ABI 1 在阶段一从未接收注册，现在返回 UNSUPPORTED。ABI 2 的描述和完整回调表必须设置版本及
struct_size。核心复制函数表和最多 63 字节名称；context 仍由驱动拥有，模块和 context 必须存活到
成功注销。这里只提供注销屏障，尚未与通用模块卸载器自动互锁；驱动不得先卸载再注销。

| 回调 | 必须满足的契约 |
| --- | --- |
| `query_op` | 无副作用；capabilities 仅粗筛，逐条确认格式、Alpha、量化规则、步长、裁剪、对齐及同表面重叠的完整语义 |
| `create_surface` | 创建不与 CPU 像素别名的私有设备对象；失败时 object 为 NULL；映射/DMA 地址由驱动管理 |
| `upload` | 同步复制整个 CPU 表面；返回后不得保留 view/像素地址或继续 DMA 读 CPU 内存 |
| `download` | 完成 Fence 后同步将指定设备区域复制到紧密暂存的 (0,0)；返回后不得保留 CPU 暂存地址 |
| `submit` | 接受核心指定的 generation/sequence ticket，OK 或 PENDING 表示接受；其余结果必须无写入且不保留引用 |
| `poll_fence` | PENDING 尚未完成，OK 保证操作所有设备写入已完成且不会再访问本次参数；错误需 quiesce |
| `quiesce` | OK 必须证明全部已接收工作停止；失败时核心继续保活，不能假报成功 |
| `release_surface` | 完成或 quiesce 成功之后回收设备私有对象；返回后不得再访问该对象 |

本阶段上层支持批次与依赖，底层每次提交一条设备命令，依赖已经由核心串行满足。
设备 Fence 与上层不透明 Fence 是两个类型：前者含注册代次和单调序号，后者包含整批 CPU/设备结果。
重新注册后 generation 增加，避免复位前后的同序号混淆；驱动也必须检查 ticket 的设备归属。

目前只允许一个注册后端。`g2d_unregister_driver(context)` 进入执行门后先关闭新设备派发；
已有批次仍持有对象时返回 BUSY，服务线程继续完成/恢复该批次。与正在执行的回调竞争时也返回 BUSY，
调用者应保留模块并稍后重试。没有对象后调用 quiesce，只有成功才清除函数表；成功返回后不再调用它。
无法停止的设备不能卸载，也不会把裸 HHDM/CPU 虚拟地址当作 DMA 总线地址。

显示提交与渲染继续独立：没有扫描输出、模式切换、垂直同步或 page flip 接管。
未来将合成器接入队列时，`g_compose_pixels` 等复用缓冲需要转为 Fence 完成才回收的受管理资源，
并处理缓冲年龄、脏区域、截图完成边界和显示所有权。

### 受管理提交示例

```cpp
#include <graphics/accel2d_queue.h>

G2DCommand command = {};
command.struct_size = sizeof(command);
command.type = G2D_OP_FILL;
command.dst = surface; // 调用者持有的受管理 Surface
command.rect = {10, 20, 100, 50};
command.color = {30, 80, 160, 255};
G2DFence *done = nullptr;
if (g2d_submit(&command, 1, nullptr, 0, &done) == G2D_OK)
{
    G2DStatus status = g2d_fence_wait(done, 2000000000ULL);
    // 超时时仍可保留 Fence 继续查询，或请求取消；当前调用不再需要句柄时释放它。
    (void)status;
    g2d_fence_release(done);
}
```

## 验证

```bash
python3 tests/test_accel2d.py -v
python3 tests/test_sheet_damage.py -v
python3 tests/test_animation_demo.py -v
python3 tests/test_window_paint.py -v
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja all
```

新增宿主测试直接编译生产核心，使用 ASan/UBSan：随机区域和格式差分、Alpha/coverage 全组合、
行步长/非对齐/边界字节、重叠方向、错误参数零副作用、分配失败回收、map 引用寿命和多线程
读写租约，以及注册设备不会接管借用视图路径。头文件另外按 freestanding C11 检查。
现有合成/动画测试链接同一份生产 CPU 后端，继续检查快照、局部刷新及锁边界。

`accel2d_queue_harness.cpp` 链接生产执行框架，模拟设备使用独立内存和可控完成轮询。
覆盖命令复制、引用提前释放、依赖、映射预约及回滚、取消前缀、容量背压、每个分配点失败、
按格式/模式/操作能力回退、整表版本上传、裁剪回读、同表面重叠、部分设备写入后超时、
回读半途失败、quiesce 失败隔离与重试、注销屏障、代次及四生产者并发。
模拟器和分配包装检查回调、分配、回收及等待不在元数据锁内运行。

### QEMU 复现

先通过正式全量构建和 `vdisk` 生成 FAT32 测试盘（安装有 mtools、sgdisk、mkfs.vfat、QEMU、
OVMF 及 GDB 或 llvm-dwarfdump）。所有修改只发生在临时镜像；不要覆盖已有安装。

```bash
VDISK_FS=fat32 VDISK_ROOT=/tmp/xj380-g2d-stage VDISK_IMAGE=/tmp/xj380-g2d.img \
    ./ninja -f build.ninja vdisk
python3 tests/run_graphics2d_qemu.py --image /tmp/xj380-g2d.img \
    --artifact-dir /tmp/xj380-g2d-verify --queue-probe
```

reference 默认取 HEAD 中接入 2D 层之前的五个图形/字体实现，其他模块输入与候选保持一致。
若 HEAD 已包含本次改动，使用 `--reference <接入前提交>`。runner 从正式图生成探针与参考模块，
快照内核和图形模块，实际经过首次注册、重启密码登录、原生绘图、透明 PNG、文字、
拖动、缩放、CaptureScreen、15 次文件管理器启动和控制中心外观页。比较三种状态各
320×180 区域的完整 RGB 字节，原生 ReadBufferA 另核对每帧 6,016 个矩形/原始位图像素。
PNG 输入先经过原有缩放滤波，因而通过旧新版屏幕对照检验，不用滤波前 PNG 作为黄金值。
截图覆盖的桌面/鼠标和 Dock 顺序还需结合保存图像目视检查；不声称覆盖所有 Peek 状态。

`--queue-probe` 额外向候选临时镜像放入 `graphics2d_queue_probe.cpp` 编译的测试模块，
正式镜像与默认构建不含该模块。它只发布测试工作线程，由核心的永久 2D worker 独立执行，
不通过 wait/service 协助推进。检查两条设备填充 + 一条 CPU 混色的 3,072 像素、设备挂起
1 秒后的回退及注销回收。它模拟设备协议，不访问真实显卡。
runner 保持原始登录/Ready 和内核启动代码，记录 serial、截图、产物 hash 与 result.json。
`--resume` 重用该目录的注册后临时镜像及已保存产物，用于中断后的重复桌面验证；代码改动后应
使用新 artifact-dir，避免把旧快照误作新内核验证。

### 2026-11-17 验证结果

- 阶段一正式 `./ninja -f build.ninja all -j6` 及 FAT32 镜像构建通过。
- 阶段一 QEMU：三种窗口状态各 57,600 像素与旧渲染器完全一致；读回、截图、15 次启动和控制中心通过。
  证据：`/tmp/xj380-2d-phase1-sejx7ysg/qemu2/result.json`。
- 阶段二最终 `./ninja -f build.ninja all -j1` 通过，50 项相关宿主测试通过。并发构建曾遇到 GNU ld
  内部错误，构建图测试曾遇到主机目录扫描 ENOMEM，降低并发/独立重跑后均通过。
- 最终内核 QEMU 重复上述桌面检查仍逐字节一致；真实工作线程的混合执行、超时回退和设备资源回收通过。
  证据：`/tmp/xj380-2d-phase1-sejx7ysg/phase2-final-qemu/result.json`。

这些是所测场景的回归证据；真实 GPU 驱动、硬件性能、DMA 一致性及显示翻页留待后续硬件阶段验证。
