# VMware Peek 合成命令膨胀与矩形合并

## 原因和修复

`graphics/sheet.cpp` 的 Peek 阶段原来对每一行连续的标记像素发出一条高为 1 的
`G2D_BLEND_LEGACY_PEEK` 命令。一个半透明窗口可以产生数百条命令。
ManagedCompositor 每批最多接受 `G2D_MAX_COMMANDS` 条，批次完成后才能继续录制；
因此这些扫描线会使一次合成跨越多个上传、执行和 Fence 观察周期。
异步续行保留了输入处理能力，但并未消除完成旧画面的工作量。

现在把向下连续、对应列全部被标记的区域合并为矩形。
只在该矩形被成功接受后清除其中的标记；`G2D_PENDING` 保留坐标和标记，
恢复时重试尚未接受的矩形。CPU 和 managed 路径使用同一覆盖范围，混合算式保持一致。
遮挡洞、不同长度的行及棋盘形碎片继续分别处理，不跨越未标记像素。

这与 Surface damage 历史、局部上传和局部 screen-target 更新是不同的边界：
damage 减少变化数据的传输，矩形合并减少对相同像素范围发出的命令和批次数。

## 2026-11-20 受控 VMware 对照

使用同一冻结 kernel、EFI、gfxperf 和同一源磁盘的私有副本，分别冷启动 CPU/auto。
两组均为 4 vCPU、1 GiB、1280×768，VMware 3D 开启。通过正常账户登录、桌面图标、
应用 NV 权限窗口和 RFB 输入操作。鼠标操作间隔约 90 ms。

前后 graphics.sys 只有 sheet 对象不同，其余 72 个模块对象相同；
重新编译的 before 模块所有 SHF_ALLOC 节（除 build-id）与冻结模块一致。
ELF 完整哈希由于调试路径及 build-id 不同，并非逐字节复现。

| 用例 | GPU 修复前平均合成 ms | GPU 修复后平均合成 ms | 修复后 CPU 平均合成 ms |
| --- | ---: | ---: | ---: |
| full | 44.74 | 28.27 | 9.37 |
| open | 58.30 | 35.23 | 2.56 |
| move | 105.45 | 28.80 | 7.13 |
| drag | 66.06 | 24.89 | 5.01 |

| GPU 用例 | 合成样本 前→后 | 设备命令 前→后 | render Fence 前→后 |
| --- | ---: | ---: | ---: |
| full | 15→17 | 3,068→243 | 38→18 |
| open | 35→36 | 11,606→797 | 113→36 |
| move | 41→110 | 33,324→3,565 | 284→110 |
| drag | 36→46 | 16,564→1,530 | 156→46 |

样本数会受 damage 合并和处理速度影响，不能把总命令之比当作相同帧数的加速比。
按合成样本归一化，move 约 813→32 条命令，drag 约 460→33 条。
drag 的实际客户区位置在前后两组均为 `(44,59)→(124,91)→(44,59)`。

数据是嵌套的客体阶段经过时间，包含队列、资源准备、执行及调度；不能相加、
换算成屏幕帧率，或当作输入到显示的延迟。GPU 路径仍慢于 CPU。
move 的 present-fence 失败/未完成计数由 `1/0` 变为 `23/0`，其他修复后用例为 `0/0`；
该统计也覆盖入队失败，不能直接称为 23 次设备故障，也不能忽略。
本次串口没有记录设备错误或 CPU display recovery。具体失败状态仍需进一步区分。

证据目录：

- 有效基线：`out/vmware-stutter-perf-20261120-frozen-r2/result.json`。
- 单对象构建：`out/vmware-peek-coalesce-20261120/build-inputs.json`、`baseline-sections.json`。
- 修复后：`out/vmware-peek-coalesce-20261120/perf-after/result.json`，同目录保留原始报告、串口和输入轨迹。
- 画面验收：`out/vmware-peek-coalesce-20261120/desktop-after/result.json`。

初轮 `out/vmware-stutter-perf-20261120-frozen` 的窗口定位未可靠验证实际拖动，且最终失败，
不得以其 drag 数据作为有效基线。

## 正确性回归

生产 sheet 合成、managed compositor 和延迟设备适配器组成的宿主回归检查：

- 连续矩形含 opaque 遮挡洞：8 条命令、1 批。
- 棋盘碎片：2,720 条命令、22 批，实际进入 PENDING 续行。
- Peek alpha 为 0、128、255；裁剪范围外像素保留；与标量逐像素参考完全一致。
- 未完成批次不提前发布，恢复后没有重复混合、漏像素或错误清除标记。

该新增测试使用修改前 sheet 源码时，会因连续区域仍产生多批次而失败。
相关 9 项宿主回归全部通过；ASan/UBSan 开启，LeakSanitizer 设置遵循各测试既有配置，
其中 sheet harness 原本关闭泄漏检测。

真实 VMware 中 CPU 和 auto 各 10 个 probe frame 的 mismatches 全为 0；
初始、拖动后、缩放后三个客户区的 SHA256 分别相等。
auto 首帧记录 8 条设备命令、0 条 CPU 命令，无 CPU display recovery。
这证明已测试画面的正确性，不等于交互延迟验收。

## 双 scanout 命令合并和指针测量

区域呈现还需要维持两个交替 scanout 的完整内容。原实现分别为两个缓冲上传常量、
绘制和解绑，加上 screen-target present，每帧需要七次同步协议往返。
两个缓冲的布局和尺寸相同，现在共享一次常量上传，把两个 draw 与完整解绑放进同一有界
命令流，然后提交 screen-target 更新，稳态共三次往返。回调返回前仍完成复制和解绑，
不会留下可以被 core 缓存淘汰的源引用；失败作废两个 scanout，下次完整重试。

生产 backend/像素编码器的 `test_svga_present` 回归验证交替缓冲的六帧独立 damage、
三个阶段分别失败后的完整重试、绑定退休和三次往返，ASan/UBSan/LSan 开启。
core 另检查 A→B→A 呈现源切换和缓存淘汰，确保不会把某个 Surface 的局部历史套在另一个背景上。

同一冻结环境中，仅再替换 backend 对象的结果如下。阶段互相嵌套，不能相加。

| GPU 用例 | Peek 后合成 ms | 再合并 scanout 后合成 ms | 呈现 Fence ms 前→后 | 后测失败/未完成 |
| --- | ---: | ---: | ---: | --- |
| full | 28.27 | 30.22 | 14.66→11.40 | 0/0 |
| open | 35.23 | 27.74 | 16.97→9.48 | 1/0 |
| move | 28.80 | 27.55 | 22.39→23.89 | 17/0 |
| drag | 24.89 | 23.64 | 11.66→8.51 | 0/0 |

这一次采样没有证明所有用例都更快；move 的呈现时间仍高，失败统计仍包含未区分状态的入队拒绝。
不能把协议往返减少直接换算为整帧加速比。
证据在 `perf-batched/result.json` 和 `batch-build-inputs.json`。

初次画面验收 `desktop-batched/result.json` 的 CPU 组完成，auto 在启动前转换磁盘时因
宿主 `ENOMEM` 失败，整体 FAIL 记录保留。宿主压力恢复后，`desktop-batched-auto-r2/result.json`
的 auto 补测通过：十帧像素无差异，initial/moved/resized 三个客户区的 SHA256
逐项等于前述 CPU 组。源磁盘未改变。

普通登录桌面后进行 24 次等可见位置确认的鼠标移动，以及 4 秒 120 Hz 轨迹：

| 组 | 定位移动延迟中位数 ms | P95 ms | 轨迹可见位置变化/秒 |
| --- | ---: | ---: | ---: |
| Peek 前 auto | 62.03 | 110.73 | 30.00 |
| Peek 后 auto | 59.76 | 87.38 | 28.98 |
| 再合并 scanout 后 auto | 57.31 | 66.31 | 26.25 |
| Peek 后 CPU 配置 | 38.31 | 46.62 | 52.50 |

证据分别在 `pointer-before`、`pointer-after` 和 `pointer-batched` 的 `result.json`。
测量通过认证的回环 RFB，包含宿主显示、传输和观察采样间隔；auto 的采样间隔中位数约
30–34 ms，CPU 约 16 ms。这些小样本不能当作物理 input-to-photon，也不能把可见位置
变化率当显示帧率。GPU 仍比 CPU 慢，**本轮尚不能宣称鼠标卡顿已彻底解决**。

## 小区域按成本选择 CPU 合成

继续对同一冻结环境做单 sheet 对象试验：面积不超过 16,384 像素的 damage 直接使用
已有 CPU 合成，仍交给原生 VMware 显示路径呈现；较大区域继续 managed GPU 合成。
`pointer-small-compose/result.json` 的 24 次定位移动中位数为 40.59 ms、P95 46.99 ms，
4 秒轨迹可见位置变化约 40.75 次/秒。这个阈值是本次工作负载的保守策略，不是通用 GPU/CPU
性能分界，也不代表 CPU 与 GPU 可以不计上传、回读和调度开销直接比较。

生产策略通过 `graphics_gpu_prefer_cpu_compose()` 限定在图形工作线程、已启用的 VMware
加速输出及非空小区域；其他 backend 保持现有策略。CPU 和 GPU 使用相同合成语义，
仍通过既有 damage 队列、私有快照和 framebuffer 发布路径，不抑制输入或应用启动。
因此小区域没有设备合成命令并不表示 native display 已被关闭。

新增回归检查阈值边界、CPU/其他 backend 不启用此策略，并执行 GPU→CPU→GPU→CPU
实际 sheet 合成，核对像素、待完成批次和发布次数。两项受影响回归补测通过。
最终独立构建（`binaries-v2/manifest.json`）的指针观测在
`out/vmware-fix-final-20261120/pointer/result.json`：中位数 39.78 ms、P95 52.20 ms，
可见位置变化约 38.75 次/秒，原生 VMware 输出仍启用。
这支持本次小区域策略改善受控环境中的指针响应；用户原来的 VM 尚未用本版完成冷启动复测。

## 关闭 3D 的独立冷启动对照

`auto` 配置配合 VMware 3D 关闭，与显式 `cpu` 配置是不同输出路径，需单独验收。
`perf-no3d/result.json` 完成四个用例，串口确认 CPU display recovery 成功且首帧可见，
没有 native frame；设备命令数为 0，全部阶段失败/未完成为 0/0。
full/open/move/drag 的平均合成时间依次为 9.85/2.53/6.02/4.78 ms，拖动坐标验证通过。
同版二进制的独立指针观测 `pointer-no3d/result.json` 通过，24 次定位移动可见延迟
中位数 25.11 ms、P95 38.81 ms，4 秒轨迹可见位置变化约 46.00 次/秒。
同样包含宿主/RFB 开销，且不同轮次存在宿主负载和采样差异，不能仅凭这些数值为两条
CPU 输出路径排名。至少本次关闭 3D 的冷启动未重现开启 GPU 路径的高延迟。
这组受控结果不能证明用户的历史挂起会话运行了同版内核。

## 用户虚拟机的单独证据

只读检查本地登记的 `XJ380` 虚拟机保留日志，发现
`2026-11-20T01:48:51Z` 明确记录 `3d disabled`、`supports3D bool 0` 和 `MKSBasicOps`；
该次运行从 `.vmss` 挂起状态恢复。`XJ380 SATA` 的 `2026-11-19T07:41:02Z` 日志同样禁用 3D。
这些历史记录不证明用户之后的新运行采用同一配置，但不能把它们与开启 3D 的受控 auto 组混为一谈。
更换磁盘也不证明从挂起状态恢复的客体已经加载新内核。

随后再次只读检查，发现原 VM 的日志已更新：`2026-11-20T07:36:04Z` 开始的新运行在
`07:36:06Z` 明确记录 `at power on (3d enabled)`、`DX12Renderer` 和
`supports3D bool 1`，`checkpoint.vmState` 为空。此前禁用 3D 和挂起恢复的记录仅代表历史，
不能套用于这次运行。对应仓库 `serial.log` 当时只有 2,937 字节，停在 IDE 初始化，
没有 GPU 初始化或可见首帧记录，因此宿主启用 3D 仍不能证明客体已运行原生 GPU 路径。
摘录和文件哈希保存在 `out/vmware-fix-final-20261120/user-vm-3d-evidence.json`。

用户反馈的 1572×946 已确认为 VMware 窗口或缩放尺寸；本次测试的客体始终为 1280×768。
保留给另一台机器测试的 `XJ380-installer.iso` 没有重新生成或覆盖，仍不包含本轮 Peek 合并。

## 独立提交验证

从诊断基线 `28ccb3a6` 与其已提交子模块导出独立源码，仅加入本轮所选修改。
使用项目 `./ninja` 编译 kernel.krl、graphics.sys、BOOTX64.efi 和 gfxperf.elf 成功，
24 项图形 core、旧后端、区域呈现、Peek、输入及 poll 回归通过。
主要宿主回归开启 ASan/UBSan/LSan；sheet harness 保留原有关闭泄漏检测的设置。

`out/vmware-fix-final-20261120/desktop-r3/result.json` 用这套独立构建的内核与模块完成
CPU/auto 冷启动、正常登录、应用、拖动、resize 和截图验收：各十帧 mismatches 均为 0，
initial/moved/resized 客户区 SHA256 分别一致，源磁盘未变。
前两次启动前的探针链接对象缺失和相对镜像路径错误记录保留；没有作为通过结果。
该最终候选包含本轮新增的呈现源切换保护；前述冻结环境性能对照不包含该内核边界修复，
不能以最终构建的哈希冒充此前性能组的哈希。第一版二进制清单位于同目录 `binaries/manifest.json`，
随后加入小区域策略的最终版本为 `binaries-v2/manifest.json`，两版证据分别保存。

## 最终小区域策略版本的复验

`out/vmware-fix-final-20261120/desktop-v2/result.json` 使用 `binaries-v2` 的同一套
kernel、graphics 和 EFI 通过 CPU/auto 冷启动、登录、应用、拖动、resize 和截图。
两组各十帧 mismatches 全为 0，三个客户区 SHA256 分别一致，源磁盘未改。
auto 首帧使用设备命令并确认 native frame visible，无 CPU display recovery。

同版 `perf-v2/result.json` 完成四个场景，并验证 drag 客户区确实往返
`(44,59)→(124,91)→(44,59)`。它是最终整套独立构建的复验，不是此前的单对象冻结对照。

| GPU 用例 | 平均合成 ms | 平均呈现 Fence ms | 呈现失败/未完成 |
| --- | ---: | ---: | --- |
| full | 22.00 | 11.78 | 0/0 |
| open | 14.08 | 8.37 | 0/0 |
| move | 26.76 | 26.76 | 13/0 |
| drag | 19.34 | 9.94 | 0/0 |

合成、snapshot、CPU 发布均没有失败或未完成；move 的 13 次呈现统计仍包含入队拒绝，
未采样具体返回状态，不能断言全部是 BUSY，也不能从没有设备恢复日志推断这些尝试成功。
最终结果为诊断采集 COMPLETE，而非所有阶段零失败的性能验收。

原始 app-call 失败/未完成依次为 194/0、167/0、261/0、174/0。
基线 `graphics_syscall()` 创建 `GraphicsPerfScope` 后，正常 `return true` 前没有显式
`finish()`，析构会按默认失败记账；未处理的系统调用也进入了这个采样范围。
因此这些数不能当作应用调用实际失败次数。已向诊断布点的维护会话报告；本轮保留原始记录，
未通过改写结果或替换冻结二进制把它们归零。该口径问题也不能解释或消除独立的 present-fence 计数。
