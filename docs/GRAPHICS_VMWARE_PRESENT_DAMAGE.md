# VMware 桌面呈现：局部镜像复制、上传与扫描输出

## 当前改动的范围

`graphics_gpu_service()` 继续由永久图形工作线程调用，最多每约 16.7 ms 尝试一次提交；
已有呈现 Fence 尚未完成，或者 framebuffer 与串口叠加层的 generation 都未改变时，不提交新帧。
优化减少 VMware **有变化的帧**中 mirror 到受管理 G2D Surface 的 CPU 复制量，
并通过可选回调贯通设备局部上传和扫描输出。VirtIO 和 Intel 的 mirror 复制仍采用完整策略。
Peek 命令合并及新的 VMware 分段对照见 [GRAPHICS_VMWARE_PEEK.md](GRAPHICS_VMWARE_PEEK.md)。

在此前的路径中，鼠标只改变很小的区域，也会复制整个 mirror，发布整个 Surface 的新版本，
随后上传整个设备表面、复制到私有 scanout 并呈现。窗口拖动还会叠加合成工作。
这构成交互卡顿的候选开销，不能代替 VMware 实机耗时测量或证明它是唯一原因。

## 局部复制的发布与重试

实现位于 `kmod/graphics/gpu_runtime.cpp` 的 `present_accelerated()`：

1. 先获得目标 Surface 的 CPU 写租约；失败时保留 fbdev 的待呈现 damage。
2. VMware 消费 `fbdev_take_present_damage()` 返回的区域并集。
3. 只有目标 Surface 已有完整有效内容、叠加层未变化，且 damage 非空并完全在屏幕内时，
   才把该矩形从 mirror 复制到 Surface 的相同坐标。矩形外的像素保持此前的完整图像。
4. 首帧、设备恢复后的首帧、串口叠加层变化、缺失或非法 damage，均完整复制。
5. 释放 CPU 租约后再提交呈现。复制、CPU 发布或入队失败时，把 Surface 的局部复制资格作废；
   下一次尝试完整复制，补齐此前已经消费的区域。只有入队成功才确认本次观察到的 generation。
6. 等待 Fence 期间不再访问该 Surface。Fence 失败仍进入原来的恢复和所有权退休流程，
   后续重新加速必须先完整复制，不能继承故障前的局部更新资格。

generation 在读取 damage 之前取样。若另一个生产者此时发布更新，不能把稍后读取到的较新
generation 当成本次帧已经包含的内容；保留旧取样值使后续服务再次检查更新。
如果某个更新的 damage 被提前合并消费，但其 generation 随后才发布，下次缺失 damage 会完整刷新。
这与已有的并发 framebuffer 复制语义一致，不增加像素快照或改变窗口锁。

fbdev 继续合并旧光标、新光标及窗口移动涉及的区域；消费者不应只提交新光标或新窗口位置。
CPU 回退路径的 `VmwareSvga::present_cpu()` 仍使用自己的 shadow/damage 比较。
其行内首个变化像素哨兵必须与 `scan_x2` 一致，不能与完整屏宽比较，否则内部局部矩形会漏刷。

## 计数接口与测量

`include/graphics/gpu_runtime.h` 提供：

```cpp
GraphicsGpuPresentStats stats{};
graphics_gpu_present_stats(&stats);
```

计数在本次启动期间累积，不因为设备恢复而清零；每个字段原子读取，多个字段不构成一个事务快照。
调用方应在同一测试阶段前后取样，必要时等待该阶段的呈现 Fence 退休。
统计覆盖所有加速输出的镜像复制，但只有 VMware 启用局部复制策略。

| 字段 | 含义 |
| --- | --- |
| `full_copies` | 成功执行完整 mirror 复制的次数 |
| `partial_copies` | 成功执行小于整面的矩形复制的次数 |
| `copied_bytes` | 上述成功复制的可见像素字节数，不含行尾 padding；入队随后失败也计入实际复制工作 |
| `copy_time_ns` | `g2d_blit()` 的累计时间，包含失败尝试；不含 GPU 上传、执行或可见显示延迟 |
| `queued_presents` | 呈现成功入队次数，不等于已经显示完成的帧数 |
| `copy_failures` | CPU 复制或 CPU 租约发布失败次数 |
| `map_failures` | 获取 CPU 写租约失败次数，此时没有消费 damage |
| `present_failures` | 呈现入队失败与已入队 Fence 错误的累计次数 |
| `damage_fallbacks` | 已具备局部复制资格且叠加层未变，但缺失或非法 damage 导致完整复制的次数 |

例如 1280×768 的完整像素复制是 3,932,160 字节；32×32 区域是 4,096 字节。
这个比值只说明 CPU 镜像复制的字节量，不能表示整帧耗时或 GPU 传输按相同比例下降。
应同时取样 `g2d_device_stats()` 的 `uploads/upload_bytes`，区分这两个边界。
不要逐帧打印统计：串口叠加层本身会改变图像，并触发完整复制。

## SVGA 是否支持局部扫描输出

协议有相应能力：VMware 的 `SVGA3dCmdUpdateGBScreenTarget` 包含 screen target ID 和
`x/y/w/h` 更新矩形；`SVGA3dCmdUpdateGBImage` 提供 image/box 区域更新。
协议定义可参阅上游保留 VMware 版权及 MIT 许可选项的
[svga3d_cmd.h](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/vmwgfx/device_include/svga3d_cmd.h)。
本次没有引入新的上游实现或链接依赖。

当前实现贯通了这些矩形：

1. Surface 保存最近 16 个内容版本的 damage。CPU 写租约和设备结果回读均发布对应区域。
   跨版本合并时缺少记录、历史过期或设备对象内容未知，回退完整更新。
2. `G2DDriverOps3::upload_region` 和 `G2DDisplayOps::present_damage` 是可选尾部字段。
   注册时按 `struct_size` 检查，旧短表无需包含新字段；旧模块继续调用完整上传/呈现。
   上传仍同步消费 CPU borrow，不保留借用指针。
3. 上传内容版本和已呈现版本分别跟踪，只在对应回调成功后推进。
   失败不能让下一次局部更新跳过未成功提交的像素。
   切换呈现源 Surface 时完整更新；缓存淘汰时清除上次呈现对象的身份。
4. `SvgaGuest::upload_region()` 仅写对应 MOB 像素，局部更新发送 `UpdateGBImage`，
   完整更新保留原 `UpdateGBSurface` 命令。screen target 的更新携带矩形。
5. 两个私有 scanout 都同步相同 damage，保持相同的完整源内容。
   任一 scanout 未初始化或发生失败，下次先完整更新两个缓冲，避免交替显示漏掉旧变化。
   显示回调返回前完成复制及解绑，不保留可能被缓存淘汰的源对象。

原有 Fence、quiesce、DMA 生命周期和 CPU checkpoint 规则继续适用。
核心宿主回归还检查真正的旧短 callback table、历史溢出及局部/完整回退。
真实 Workstation 的窗口拖动、resize、CPU/GPU 像素对照已通过；
交互延迟仍需单独测量，不能从功能通过推断。

## 已有专项验证

```sh
python3 -m unittest tests.test_gpu_present_damage tests.test_svga_cpu_damage \
    tests.test_svga_poll tests.test_fbdev_output tests.test_accel2d -v
```

`test_gpu_present_damage` 抽取实际的 `mirror_view()`、`present_accelerated()`、统计读取与
`graphics_gpu_service()`，链接生产 `surface.cpp/cpu.cpp`。仅时间、damage 发布和 GPU 呈现传输使用适配器。
ASan/UBSan 检查两种像素布局、不同 source/target 行距和 padding、矩形外像素保留、字节计数、
空闲跳过、挂起 Fence 的 Surface 预约、CPU map 忙、入队失败后完整重试、复制错误、
Fence 故障后的完整复制、叠加层变化、缺失/非法 damage、非 VMware 原策略及并发发布。

这些测试证明 CPU 镜像复制策略和重试边界；不构成真实 VMware 的鼠标/拖动延迟测量。
设备区域上传、双 scanout 和 Peek 的实机验收与计时边界见上述独立文档。

## 2026-11-20 当前构建的验证记录

标准 `./ninja -f build.ninja kmods -j8` 成功，以上 8 项 host 回归全部通过。
1280×768 的测试实际完整复制为 3,932,160 字节，24×21 的示例局部复制为 2,016 字节；
两种像素布局均校验了区域外像素和行尾 padding。

使用当前原版二进制运行 `tests/run_graphics_desktop_vmware.py --mode both`，
完成正常账户登录、桌面图标启动、窗口拖动、缩放及截图。CPU 与 auto 各有 10 个 probe frame，
像素不匹配均为 0；initial/moved/resized 三个客户区的 SHA256 在两组间分别一致。
auto 确认使用 VMware native 输出和 GPU 合成，测试结束后两个独立 VM 均已退出，源磁盘哈希未变。
其串口记录 `devcap_3d=1`、初始化 `status=0`、`native frame visible width=1280 height=768`，
以及 `device_commands=129 cpu_commands=0`；VMware 日志记录 3D 开启和 `DX12Renderer`。
因此这次受控 auto 验收没有使用 CPU fallback。

用户另一次更新 VMware 磁盘后仍报告鼠标和拖窗卡顿；1572×946 已确认是宿主窗口/缩放尺寸，
不能当作客体模式变化。本次受控测试的 3D 证据也不能证明用户那次 VM 的 3D 状态：
需要对照那次实际 `.vmx`、串口初始化/回退日志和 `vmware.log`，再区分 GPU 与 CPU 输出路径。
后续在 `2026-11-20T07:36:06Z` 的原 VM 新日志中已确认宿主 3D 开启、`DX12Renderer` 和
`supports3D=1`；当时串口记录尚未到 GPU 初始化，不能证明客体输出路径。
本轮最终小区域策略及独立构建复验见 [GRAPHICS_VMWARE_PEEK.md](GRAPHICS_VMWARE_PEEK.md)。

- 结果：`out/gpu-vmware-desktop-20261120-present-damage-host/result.json`。
- 原版 graphics.sys：`17069b2cbeaee805eed3b448f2a870a81fc75782c8e43fee959982798c211a80`。
- 内核：`6425d0db4fb565786b4bcbd4c269e02c8d1a101ec3247f64432a0a286166d37f`。
- EFI：`4e392df38d9af51a3d7ec5f7945dbab2a03308a93861b0a7597c492f9fbfd3b7`。

### 计时对照的完成边界

另行复用 `out/vmware-mouse-diag-20261119/diagnose_pointer.py`，在专用 VM 中正常登录桌面后，
使用 24 次等画面确认的定位移动和 4 秒 120 Hz 轨迹测量。计时模块从当前对象集合复制、重链接，
未加计时的重链接结果与上述原版模块完全一致；计时只写入 `out/` 下的源副本。
没有在生产鼠标、窗口、sheet 或 GPU 驱动中加入诊断注入。

计时记录先存内存，运动结束后一次性输出。当前 ManagedCompositor 已有异步续行；
本次 kind 4 记录的是批次接受至调用方观察到完成的 Fence 生命周期，
包含队列、资源准备、GPU 执行、回读与调度，不能称为图形线程同步阻塞时间或 GPU 运算时间。

CPU 组完成：可见光标位置变化约 51.75 次/秒；客体输入排队中位数 2.21 ms、P95 5.16 ms，
505 条报告与应用记录均匹配，诊断记录无溢出。可见率来自认证的回环 RFB，包含宿主显示及传输影响。

auto 组完成了运动输入，但在结束日志导出期间宿主 Python 读取串口文件报 `ENOMEM`。
随后两次补测在读取源磁盘计算 SHA256 时就遇到相同错误，均未启动 VM。
因此这组性能对照整体仍为 **环境阻塞、未完成**，不能计为性能通过，也没有有效的 auto 可见率结论。
当时宿主同时有其他获授权的 QEMU/Python 任务；本次没有停止它们或改变宿主内存设置。
后续复查的 SwapFree 仅约 16 KiB，已提交虚拟内存约 23 GB；未在该压力下继续启动性能 VM。
需要在宿主压力恢复后补齐 auto 指针可见率和拖动延迟，而不是把像素一致性通过解释为交互性能通过。

失败组导出前已完整写入的聚合计数仍可用于定位下一步，但不能代替完整性能验收：

| 已取得的 auto 计数 | 结果 |
| --- | --- |
| 合成矩形 | 271 次，平均约 13.95 ms |
| 合成 Fence 生命周期 | 271 次，平均约 13.77 ms |
| SVGA 源表面生命周期 | 创建 5 次、退休 1 次 |
| native present 回调 | 186 次，平均约 4.60 ms |
| G2D 设备上传 | 436 次，共 735,887,360 字节 |
| G2D 回读到 staging | 271 次，共 1,182,608 字节 |
| mirror 的成功 CPU 复制 | 114,348,472 字节，累计约 14.66 ms |
| 上述 CPU 复制分类 | 完整 28 次、局部 186 次；呈现成功入队 186 次 |

各类耗时相互包含，不可相加。CPU 复制计数包含随后未成功入队的工作，不能与入队次数一一对应。
`download_bytes` 是逻辑 staging 字节；当前 `SvgaGuest::download()` 仍先发送完整 GB Surface
readback 命令，这个小计数不证明设备只同步了同样大小的区域。
容量类源缓存已使这一组生命周期计数远小于旧基线；旧报告的资源抖动次数不应套用于当前代码。
整面上传、回读同步和 present 回调仍有成本，需要先补齐相同环境下的完整对照再决定优化优先级。

计时证据与失败原因保留在 `out/gpu-vmware-present-diagnostic-20261120/analysis.json`，
源变换和哈希见同目录 `timed-binaries-final/manifest.json`。
