# Linux 图形应用与原生桌面集成

本文是正在实施的兼容层方案和验收记录。最终目标是：**未经修改的 Linux
桌面版 VS Code 在 XJ380 原生窗口中运行，可以编辑、保存并使用终端和扩展宿主。**
Minecraft 暂缓；JDK、显卡驱动由其他工作流推进。本方案先使用软件绘制。
本文中的待办项不代表已有实现。

## 当前验收范围

下表是已有证据与缺口，不是总体验收通过声明；各轮固定产物和失败记录见后文。

| 验收项 | 已有证据 | 仍需完成 |
| --- | --- | --- |
| 原版 Linux 程序与原生窗口 | 第 130 轮普通入口启动，两工作台分别参与原生 Dock 管理，编辑和终端通过，正常关机盘 3223 个原包文件哈希一致；第 128 轮另有关闭后重启证据；第 151 轮显示原生工作台窗口（关闭沙箱/GPU） | 稳定输入、启动超时、装饰协商及两种标题栏验收；当前试验关闭沙箱/GPU |
| 文件编辑与持久化 | 第 130 轮双窗口保存及自动刷新；第 136 轮实际保存 `xj380edit136`，第 137 轮独立冷启动工作台和正常停止盘均读回该文本 | 其余失败项修复后的合并复验及 UTF-8/中文编辑 |
| 两个窗口与管理 | 第 130 轮两工作台均经原生 Dock 最大化和关闭，双窗口文件打开、保存及自动更新实际通过，无用户页故障 | 第 130 轮有一次分配失败、输入延迟，第二窗口扩展探针无工作区而失败；关闭后 128 MiB 碎片条件下重新启动仍需复验 |
| 终端与扩展 | 第 136 轮集成终端写入并读回 `terminal136.txt=xj380term136`，停止盘精确匹配；第 138 轮首次扩展 PID 23 完成探针，重启后 PID 127 启动且窗口仍可切换文件；第 151 轮新探针完成报告读回并打开编辑器 | 第 138 轮新宿主错过 60 秒 ready 期限，未再次激活探针；第 151 轮未验证宿主重启后的新激活。shell 环境、ptyHost 心跳、辅助进程失败及 PTY 信号/尺寸变化仍待解决 |
| 共享文件映射 | 同一 Linux ELF 八项在 Linux/单核/四核通过；关机磁盘字节与 fsck 通过 | EOF 故障恢复、整页映射截断、异步/失效同步 |
| 输入、弹窗、剪贴板 | 第 86 轮实际编辑与终端字节正确；第 87 轮 VS Code 与原生 Run 双向 Alt+Tab、切换后原生输入和鼠标移动通过；新服务独立四核 50 键及 Ctrl+P 通过 | 第 86 轮双 Code 时的原生停顿仍未确定根因；第 87 轮终端重复字符，第 88 轮终端完整回显超过两分钟，显示通道一次采样未见积压；popup/subsurface、跨应用剪贴板、中文 IME |
| X11 与 Xwayland | 保留独立 Xwayland + XWM 架构 | 精确版本与许可审查、运行库/协议支持和真实 X11 应用验收 |
| Linux 子进程等待 | 固定内核 `9d114179…` 的单核和四核 TCG 来宾都通过同一 Linux ELF 的 9 组 waitid 检查并正常关机；第 125 轮未记录未知 syscall 247，283 个 fork PID 均有回收记录 | 完整资源计数与反复启动复验；暂停/继续子进程事件暂不支持 |
| 退出与回收 | 第 136、138 轮快捷键关闭后主进程及全部已记录 fork PID 有回收日志，空闲样本恢复约 5.47 GiB；原生启动器主动关机、QEMU 退出 0，文件系统 clean 且无需日志恢复；第 151 轮超时后由运行器强制终止 | 全部 FD/共享页及进程回收尚未验收；第 151 轮没有干净关机，历史异常停止事实保留 |

## 本地一键打包与启动

在仓库根目录运行：

```sh
./ninja vscode
```

该目标先构建 XJ380，再从本地锁定缓存校验并打包 VS Code 1.147.0、已审查的 Linux 图形运行库和独立系统镜像 `out/vscode/XJ380-vscode.img`，随后启动图形桌面。VS Code 和图形运行库只从本地锁定缓存读取，不会自动下载；缺少或校验失败的缓存会让打包停止。它不会把 VS Code 加入常规 `XJ380.img` 或发布镜像。构建所需的仓库依赖和基础运行时缓存也需已准备好。QEMU 使用 `-nic none`，来宾没有网卡。

首次启动时完成 XJ380 用户账户创建和登录。在文件管理器中双击 `/apps/vscode/code`，或在桌面运行框中输入：

```text
/apps/vscode/code
```

如果 XJ380 询问是否允许 `linux-gui` 读取该文件，请确认请求的路径后再授权。验收默认启动时使用原版可执行文件和默认参数。本文中的旧诊断记录有时使用 `--no-sandbox`，这些运行不计入默认沙箱验收。

后续运行 `./ninja vscode` 会复用该镜像和其中的账户、文件及 VS Code 配置。镜像与当前锁定运行库或 XJ380 构建不匹配时，目标会停止以保留镜像数据；可用新的 `VSCODE_IMAGE` 路径生成并启动独立镜像。默认会在可用时使用 KVM；当前环境没有 KVM 时明确回退到 TCG。可通过 `VSCODE_ACCEL=kvm` 强制要求 KVM，通过 `VSCODE_IMAGE=out/vscode/XJ380-vscode-next.img` 选择另一个镜像路径。

第 147 轮补充了扩展宿主启动基线：四核 KVM、6 GiB、无网卡下，固定集成内核
`d9884f32f8529300ae2945ef503edc8e9eefd78f81fe82472555a8087acc6f58`
使用原版 Code 和 Electron `utilityProcess`/MessagePort 分支，连续两次收到原版
Ready 字节 2，分别耗时 10845.846、4259.510 ms；发送原版 Terminate 字节 3 后均
正常退出 0，没有强制清理。原来的 60000 ms Ready 期限保持不变。相同脚本的宿主
Linux 对照分别为 975.072、712.810 ms。来宾正常关机，只读 fsck 返回 0，原版输入
文件哈希一致；结果为 `utility-bootstrap147-kernel-baseline/result.json`。

这仍是 headless 私有诊断入口，没有 renderer 的 initData、扩展激活或桌面窗口，
不能计为扩展宿主功能重启或图形验收通过。第 146 轮旧固定内核在相同内存配置下
错过 Ready 期限；两轮内核来自不同时间的共享集成状态，尚未隔离导致差异的修改。
第 147 轮基线在批量页表撤销实验编译前已通过，因此该实验及其测试已隔离保存到
`utility-bootstrap147-development/withdrawn-page-batch-experiment/`，相关六个文件
恢复到实验前的已核对快照。

第 148 轮已从第 136 轮正常停止盘克隆，仅替换上述固定原生内核和 EFI 绑定，
保持其余六个组件、原版 Code、用户配置、四核 KVM、6 GiB 和无网卡。普通登录、
Run 和可见授权成功，主进程 PID 5 创建一个独立原生窗口，但内容持续停留在初始
黑色页面，没有显示工作台。本轮新日志目录只有 main 和 mcpGateway 日志，没有
renderer 或扩展宿主日志；扩展报告仍是继承文件，未尝试扩展宿主重启，不能计为
图形或扩展验收通过。实际主进程参数已逐项核对，未加入 profiler、私有诊断入口、
禁用扩展或修改原应用超时。

点击原生关闭按钮后，主 PID 5 正常退出并有回收记录，桌面仍能打开控制中心和
原生启动器。通过启动器主动关机，QMP 记录 `guest=true, reason=guest-shutdown`，
QEMU 退出 0，没有强制终止；串口尾部截断，未声称观察到完整 S5 标记。停止盘
只读 fsck 返回 0、superblock state=1、journal 无需恢复。3223 个原包文件、
七个固定组件、源盘和只读基底哈希一致。没有分配失败或内核故障标记，但全部
FD/共享页回收仍未验收。有限次只读线程采样显示 futex、poll、epoll 等待及空闲
CPU；PID 19 实为 NetworkService，不能把它误记作 renderer，也不能由这些非原子
样本推断 TLB 死锁或某一次 futex 永不超时。随后从保存的原生启动器标准错误日志中
扣除第 136 轮源文件的 473554 字节精确前缀，取得本轮新增 4575 字节：Chromium
日志明确标记 renderer 为 PID 13。它继承的 zygote argv 本身不足以识别角色；
本次角色确认来自应用自己的日志，尚未由此定位停滞原因。

本轮已停止、审计并归档到本机
`/mnt/d/xj380-vscode-evidence-20261124/vs148-current-kernel-preserved/`；停止盘
`vs148-stopped-system.img` SHA-256 为
`3327bc7cf2889c63551b11e59c42e28d6e1deb53419e2ccae47735d2087624f2`。
原始证据逐文件核对后释放临时副本，重复分区经完整盘对应范围逐字节比较后释放，
完整盘与 qcow2 保留。终态见 `run148-continuation.json`，核验见
`run148-post-stop-audit.json`、`run148-storage-retention.json`。下一步先定位真实
图形启动在 renderer 日志出现前停滞的原因，再复验工作台和扩展宿主功能重启。

第 149 轮（2026-11-25）复用了第 148 轮核验的只读基底，保持四核 KVM、6 GiB、
无网卡、原版应用与固定组件。普通桌面登录、Run 和可见授权成功，工作台出现并
创建独立原生窗口。本轮命令额外加入 `--enable-logging=stderr --verbose`，所以
普通启动参数完整性未通过。初始扩展报告来自旧运行，未确认本轮首次激活；后续
观察到扩展进程 PID 36 的新报告及 `readbackVerified`、`editorOpened`，但没有独立
确认扩展宿主重启后编辑器仍可用。当前轮编辑保存与终端读写、双窗口、剪贴板、IME、
Wayland/X11 均未完成验收，整体 `vscode_acceptance=false`。

通过原生关闭按钮退出应用，再从桌面关机；QMP 记录 guest shutdown，QEMU 退出 0，
只读 fsck 返回 0，文件系统无需恢复。3223 个原版包文件、冻结组件、源镜像和只读
基底哈希均一致。停止镜像 SHA-256 为
`a9d9116d18362e5d62ae4ed3f63022f27948b0b35f76b29852e3a4cc9af6102a`，完整盘保存在
本机 `/mnt/d/xj380-vscode-evidence-20261124/vs149-stopped-system.img`；运行证据逐文件
校验后归档到 `vs149-startup-logging-preserved/`。终态与审计见
`run149-continuation.json`、`run149-post-stop-audit.json` 和
`run149-storage-retention.json`。本轮只证明了普通桌面入口到工作台的部分进展，
不能作为 VS Code 日常使用验收通过。

第 151 轮（2026-11-25）沿用第 148 轮已核验基底和固定组件，四核 KVM、6 GiB、无网卡。
通过桌面 Run 启动 VS Code 1.147.0，保留 `--no-sandbox`、`--disable-gpu` 和
`--disable-dev-shm-usage` 诊断参数，未添加 Chromium 日志参数。画面显示原生窗口和
工作台；本轮新扩展探针报告 PID 26、`startedAtUnixMs=1795576068339`，并且
`readbackVerified=true`、`editorOpened=true`。这与继承的 PID 25、时间戳
`1795451371893` 的基线报告不同，因此可记首次扩展激活和探针读回通过。

尝试在命令面板查找 `Developer: Restart Extension Host`，但没有提交该命令；后续未取得
扩展宿主重启后的新探针报告。当前轮也没有完成编辑保存、终端新读回或应用正常关闭，
不能用桌面上已有的 `xj380edit136` / `terminal136.txt` 历史内容代替本轮验证。整体仍为
`vscode_acceptance=false`。

QEMU 在运行约 1797.651 秒、1800 秒期限到达前由运行器以 `-9` 强制结束；QMP 没有
guest shutdown 事件，不能记为应用或系统正常关机。停止导出盘与 qcow2 写入层比较一致，
SHA-256 为 `45a0ca438596d266fe870f5d1262e121c1db1417c6e181fed0126e91298f9355`。
只读 `e2fsck` 返回 0 并通过五个检查阶段，但明确跳过 journal recovery；这不证明正常
关机或 journal 已恢复。停止后审计及部分人工记录在本机临时目录
`/tmp/xj380-vs151-ordinary/`（`post-stop-audit.json`、`manual-validation.json`）；
该目录是临时证据位置，当前结论以现存材料为限。

下一阶段按稳定输入和资源峰值、普通桌面入口、原生互操作、X11 的顺序推进。
不以更换应用、修改原版应用文件或限制应用实例数缩小验收范围。

第 128 轮修复了 ELF 加载的失败路径：Linux 与原生 ELF 都使用已有的 checked
单页插入接口，首次数据页或页表分配失败即返回，并回收本次映射前缀；VMA 分配及
插入失败同样回滚。已有映射不被覆盖，Linux 原有权限与原生 NX/W^X 规则保持。
主程序成功而解释器失败时，当前解释器前缀立即回收，已加载主程序仍由调用者销毁
整个未发布地址空间。没有修改全局分配器或旧 range helper 的接口。

ELF loader 1 项、native rtld 10 项、environment 7 项、实际页表 primitive 1 项
回归通过，包含首/中/末页失败、首次错误后请求次数、VMA 失败、映射冲突、解释器
失败及显式页面/VMA 账本。ASan/UBSan 启用；environment 首次运行被不受支持的
LSan 环境中止，禁用 LSan 后重跑通过，原日志保留。生成器和 `./ninja all -j2`
通过，固定集成内核 SHA-256 为
`3ebd9fd37e8d4f2ef419b8a0963a7274fac4badb02e253a72dcac42b3d1c2f55`。
实现差异、测试、构建和固定内核保存在同一诊断目录 `elf-oom128*`。
这个确定的失败路径缺陷与第 127 轮 OOM 停滞的因果关系尚未得到独立验证。

第 128 轮真实桌面复验已结束。保持四核 KVM、6 GiB、无网卡，从第 126 轮干净盘
克隆，仅更新固定集成内核及 EFI 绑定，原版 Code、其余六个组件和用户配置不变。
普通登录、Run 和可见授权后显示工作台，冷读 `hello.txt=xj380edit125`，编辑保存
为 `xj380oom128`；终端执行 `printf xj380oom128 > a128`、`cat a128` 并返回提示符。
首次扩展 PID 23 的新报告读回及打开编辑器均成功。

本轮在首次运行期间创建第二窗口，顺序不同于第 127 轮重启后再创建第二窗口。
第二窗口显示工作台并通过原生 Dock 最大化，但 Quick Open 选中文件后没有显示
文件编辑器，第二窗口扩展宿主也出现 60 秒 ready 超时。全程记录一次分配失败，
没有第 127 轮的连续归零现象；最低重读一致样本约 36 MiB，采样不能保证捕获最短
峰值。经 Dock 依次关闭第二及首窗口后，PID 239、5 有回收记录，空闲恢复约
5.47 GiB；283 个 fork PID 中只有 276 当时缺少回收日志，未读其实际进程状态。
此时最大连续块为 256 MiB，不能作为第 126 轮 128 MiB 碎片条件已通过的证明。

同次开机内普通 Run 和可见授权再次启动成功：新主 PID 292、新原生窗口，实际
重开 `hello.txt=xj380oom128`，新扩展 PID 311、`startedAtUnixMs=1795459809015`
的两项报告标志均为 true。最终只打开了 Dock 关闭菜单，还未点击关闭，在约
1969 秒触发既有宿主内存保护：MemAvailable=301900 KiB、SwapFree=407304 KiB，
QEMU 被终止，退出 -9。最后来宾样本仍有 1035087872 字节空闲，最大块 128 MiB。
这次停止不是观察器超时，也不能记作来宾零页停滞或正常关机。

停止后只读审计核对了 3223 个原包文件、七个组件和第 126 轮源盘；`hello.txt`、
`a128` 与新扩展报告字节一致。只读 fsck 返回 0、superblock state=1，但 journal
仍需恢复，`clean_shutdown_verified=false`，没有 QMP SHUTDOWN；异常盘未挂载、
修复或再次启动。shell 环境解析、ptyHost 心跳和扩展响应超时仍可见。一次运行中
非原子的 CPU/栈采样只提示部分 CPU 位于时间读取及 epoll 等待链，不能归因 UI
迟滞，也不是 OOM 调用栈。集成内核还包含共享工作区其他改动，单次分配失败没有
调用栈归因，不能把全部改善确定归因于本轮 loader 修改。

完整停止盘 SHA-256 为
`5597d8619aaf7a545fade34f0c4381b9db38f537eceab61431c9f8588523c823`。
完整盘压缩后解压哈希一致，706 个证据文件逐个核对，保存在
`out/vscode/diagnostics/continued-desktop-20261122/vs128-elf-oom-preserved/`。
重复分区副本逐块核对完整盘后释放，完整盘保留。后续从第 126 轮干净盘克隆，
先降低本任务停止镜像的宿主内存占用，再完成正常关机和第二窗口文件操作复验。

第 129 轮准备了相同固定内核的干净克隆。第 125–128 轮完整磁盘已
迁移到本机 `/mnt/d/xj380-vscode-evidence-20261124/`，逐份复制后重读 SHA-256，
原路径保留为符号链接；已有压缩归档保持。旧轮次截图、固定产物及部分大文件
只在原件与归档逐个哈希相符后替换为归档引用，释放 790446080 字节重复临时存储。
准备盘回收全零块后，逻辑字节数和完整哈希均不变，实际占用减少 505843712 字节。

起初共享宿主的其他虚拟机负载增长，启动余量检查没有通过，准备盘也保存到上述
持久目录。资源恢复后，完整哈希核对并恢复到 Linux tmpfs，再通过原门槛启动。
普通登录、Run、可见授权、首窗口最大化、冷读旧文件、保存 `xj380stable129`、
终端 `a129` 写入及读回均已实际观察到。扩展 PID 23 的本轮新报告完成读回和
打开编辑器。请求第二窗口后串口共有两个原生窗口事件，但尚未验收第二工作台，
约 826.245 秒时观察器发现 `VizCompositorTh`（PID 11 / TID 85）的用户缺页故障，
按既有规则停止自有 QEMU，退出 -9。该次不是宿主内存保护触发。来宾最低重读一致
空闲样本为 1933312 字节，串口可见两次分配失败，另有串口丢记录；这些证据尚不能
确定具体失败调用或证明故障地址存在有效懒分配预留。观察器在完整故障报告和回收
完成前停止，也不能证明来宾本可恢复或已无法恢复。

停止盘审计确认 3223 个原包文件、七个固定组件及第 126 轮源盘未变，`hello.txt`
和 `a129` 均精确为 `xj380stable129`，扩展报告一致。只读 fsck 返回 4，journal
需要恢复，未进行挂载、恢复或修复。完整盘压缩后解压哈希一致，另有 66 个证据
文件逐个核对，归档为 `vs129-resource-check-preserved/`。停止原盘已复制、fsync、
重读核对后保存在 D 盘独立的 `vs129-stopped-system.img`，原路径保留符号链接，
与启动前准备盘分开。停止盘 SHA-256 为
`82e7024a03738a31cb07a8aa23bf16fdbbbe65ac11b3bf5a614e1e2f2dd1ddb7`。
没有降低既有运行器的内存保护阈值。准备盘 SHA-256 为
`1eb7f5348b7290f74adf447ae2c55aece17e5486ac3c1df79a87b4bfa9850f31`，
续接状态见同一诊断目录的 `run129-continuation.json`。

第 130 轮准备期间发现独立的 epoll 公平性缺口：旧 `epoll_wait` 每次从监听列表头
扫描，三个描述符持续就绪而输出容量为一时，会一直返回第一个。新增生产代码宿主
回归在旧实现上复现该失败。现使用监听队列已有的 `rr_cursor`，从上次成功交付的
最后一项之后继续扫描；没有新增 ABI 字段或修改就绪通知策略。嵌套就绪查询不移动
游标，首项复制失败不移动，部分复制成功则只推进已交付项。回调与用户复制完成后，
持快照引用重新查找仍存活的监听项，避免保存可被并发删除的节点指针。

epoll、poll、futex 两项和 FD lifetime 共 5 项宿主回归通过，包含一/二项输出容量、
不就绪项、部分用户复制、游标删除及回调期间删除/重加。原 poll 夹具在 ptrace 沙箱
内强制启用 LSan 而失败，按原夹具配置在沙箱外重跑通过，初始日志保留。独立 Linux
ELF 扩为 10 组并在宿主 Linux tmpfs 全部通过；首次把报告目录放在 DrvFS，已有的
inotify create 项没有收到通知，尚未执行到新增公平性项，保留该失败并在 Linux
文件系统用完全相同 ELF 复验。完整构建通过，固定内核
`1dbace0d30687c7aeaf80174637edf54188c9b32d59b732d1715c582c24d1658`
的单核、四核 KVM 来宾均通过同一 ELF 的 10 组检查并正常关机。两轮均为独立
1 GiB、无网卡 ABI 回归，不是桌面验收。相关证据是 `epoll-fairness130*`。第 129 轮
使用固定的第 128 轮内核，公平性缺口与 VS Code 迟滞的因果关系尚未建立。

第 130 轮准备还修复了懒分配的页表耗尽路径。生产代码故障注入确认：数据页取得
成功、后续页表分配失败时，旧 `page_map_to` 仍把物理地址零用于页表访问。现在
`lazy_tryalloc` 使用已有的 checked 单页插入接口；失败时释放新数据页和拆分草稿，
保留原预留以便重试。该接口用于运行中的地址空间时，失败回滚先拆除全部新页表、
完成远端地址转换失效，再释放页表页，避免其他 CPU 仍缓存被回收的中间表。

新的真实懒分配与页表组合回归覆盖 10 个数据页/页表分配失败位置、已有 0–3 层
页表、非对齐故障、完整预留和原表保持、零初始化及恢复后重试。旧实现的物理零
访问和只更换调用后仍缺失远端失效的对照均失败，修复后通过。相关宿主回归共
10 项通过；原目录寿命夹具缺少现有 vfork 延迟释放接口适配，补齐非 vfork 适配
后单独通过，初始失败日志保留。完整构建通过，固定内核
`c84a561e6fa042656b9959f763d1282fa9220bc061fa971af5e8a8119cf0d8be`
在单核、四核 KVM 各通过 25 组 Linux ABI 检查并正常关机，四核确认跨 CPU 映射
更新。证据为 `lazy-oom130*`。此修复不减少 fork 私有页复制峰值，也尚未证明是
第 129 轮故障根因；其后的第 130 轮桌面结果如下。

第 130 轮保持四核 KVM、6 GiB、无网卡，从第 126 轮干净盘克隆，仅更新上述
固定集成内核和 EFI 绑定，其余六个组件、原版 Code 及用户配置不变。共享宿主的
临时盘占用使原 raw tmpfs 方式无法满足启动余量，因此采用 D 盘只读 raw 基底和
Linux tmpfs qcow2 写入层。没有降低启动内存门槛或运行器保护。启动前虚拟磁盘
内容比较一致，实际 QEMU FD 证实基底以 O_RDONLY 打开，写入层为 O_RDWR。

普通登录、Run 和可见原生授权后，首窗口显示工作台并经 Dock 最大化；冷读
`hello.txt=xj380edit125`，编辑保存为 `xj380checked130`。集成终端实际执行
`printf xj380checked130 > a130`、`cat a130`，显示正确回读并返回提示符。
Ctrl+Shift+N 创建第二原生窗口，工作台显示并经 Dock 最大化；Quick Open 输入
绝对路径 `/users/guiapp/project/hello.txt`，实际打开首窗口保存的新内容。
第二窗口保存为 `xj380dual130` 后，经 Dock 切回首窗口，首窗口自动更新为
`xj380dual130`；此时两个窗口仍同时存在。截图分别为 `second-open130.png`、
`second-saved130.png`、`primary-refresh130.png`。

依次通过 Dock 关闭首窗口和第二窗口，随后经原生启动器选择关机。观察器约
1513 秒结束；QMP 为 `guest=true, reason=guest-shutdown`，QEMU 退出 0，未强制
终止。串口关机尾部被截断，不能补写不存在的 S5 标记。停机后从 overlay 导出 raw，
虚拟磁盘内容比较一致。只读 fsck 返回 0、superblock state=1、journal 无需恢复。
3223 个原包文件、七个固定组件、源盘及只读基底均哈希一致；停止盘 `hello.txt`
和 `a130` 分别精确为 `xj380dual130`、`xj380checked130`。

本轮没有新的扩展探针报告：文件仍是第 126 轮 PID 25 的继承报告。
首窗口 PID 23 的扩展日志仅记录启动和正常退出；第二窗口 PID 236 执行探针时，
因未打开本地工作区而报错，不能把随后打开单个文件算作工作区探针通过。两个
扩展宿主最终退出码均为 0，但存在间歇无响应、shell 环境解析及 ptyHost 心跳
超时。无网卡情况下的联网失败另行保留。鼠标定位期间误开原生任务管理器，
最终随系统关机；该操作不算 Code 文件操作或任务管理器关闭验收。

697 个完整内存样本中 599 个重读一致且观察到 zone 锁空闲；最低此类样本为
66461696 字节（约 63.4 MiB）。这些逐 zone 样本不是原子快照，也不保证捕获
最短峰值。串口一次分配失败，没有用户页故障。两窗口关闭后观察到
5859799040 字节空闲、最大连续块 128 MiB；最后样本为 5859397632 字节。
主 PID 5 有回收记录，fork PID 61、64、65、66、67、68、70 缺少回收日志，不能
由日志缺口直接判定泄漏或宣称完全回收。本轮未再次启动 Code，128 MiB 碎片条件
下的重启仍未验收；宿主交换压力也使本轮延迟不能直接归因于某个内核修改。

完整停止盘保存在
`/mnt/d/xj380-vscode-evidence-20261124/vs130-stopped-system.img`，SHA-256 为
`4090fd15cd02856e58d22cde006c42329d8a3a2b24dfa03123a91b1f51ebbbd0`。
只读基底 `vs130-prepared-system.img` 与写入层分别保留。完整盘压缩后流式解压
哈希一致，634 个证据文件逐个核对，保存在上述 D 盘目录的
`vs130-lazy-oom-preserved/`，诊断总目录有同名符号链接；重复分区副本在与完整盘
对应范围逐字节核对后释放。归档内有 `post-stop-audit.json`、
`preservation-manifest.json`、全部截图、应用和内存日志；续接状态在诊断总目录
`out/vscode/diagnostics/continued-desktop-20261122/run130-continuation.json`。
总体仍为 `vscode_acceptance=false`。

第 131 轮准备修复了运行时内存报告：`/proc/meminfo` 和 `sysinfo` 原来都读取
启动 bitmap 路径的 `usable_frames`，而 buddy 分配和释放更新的是各 zone 的
`free_pages`。新的共用函数逐 zone 持现有 IRQ-saving 锁读取当前空闲页；一次
只持一个锁，格式化、堆分配和用户复制均在解锁后进行。它不是跨 zone 的原子
快照；总内存字段及分配策略保持，`MemAvailable` 仍只近似为空闲物理页，没有
新增可回收缓存估计。

两个生产报告函数在旧实现上都复现分配后报告不变，修复后回归通过，覆盖非二次幂
请求、释放、耗尽、稀疏 zone、锁边界及 sysinfo 用户复制错误。buddy 碎片 1 项和
procfs 生命周期 11 项也通过；后者补齐现有 readiness 接口的无订阅者夹具适配，
最初编译失败及新适配过宽的锁断言失败保留。生成器和 `./ninja all -j2` 通过，
固定集成内核为
`b30d79ff13b8a57484195965595d8aee4c7b587230b619cec2315b9c61d82d4c`。

同一 Linux ELF `89b30f73…` 在宿主通过；旧内核单核来宾触碰 64 MiB 后两个
报告仍为 918290432 字节，按预期失败并正常关机。新内核单核 KVM（1 GiB、
无网卡）通过 4 组检查：空闲报告由 560312320 下降至 493072384 字节，释放后
恢复至 560181248 字节，错误用户指针返回 EFAULT 后仍可继续报告，最终正常关机。
初版宿主检查在释放后短时间未观察到足够回升；最终探针保留 32 MiB 变化门槛，
最多观察 3 秒以覆盖本机 1 秒 VM 统计更新间隔，旧版样本保留。四核 KVM 来宾也已
通过相同 4 组检查并正常关机：空闲报告由 560013312 下降至 492773376 字节，
释放后恢复至 559882240 字节。本缺陷与 VS Code 卡顿的因果关系仍未建立。
证据为同一诊断目录的 `memory-report131*`。

第 131 轮普通桌面镜像已经从第 130 轮 clean 停止盘准备完成，原版 Code、其余
六个组件和用户配置保持，只更新固定原生内核及绑定。准备盘 SHA-256 为
`dbea9c7f91547b6f8e3926218ba4ed8f7c2343089e17af3dff641785c862775b`，
保存在 D 盘独立的 `vs131-prepared-system.img`，Linux tmpfs qcow2 写入层比较
一致。宿主临时目录清空后，根据持久准备日志和哈希一致的准备盘恢复了空写入层；
原准备盘未重新修改。资源门槛恢复后，第 131 轮保持四核 KVM、6 GiB、无网卡，
经普通登录、Run 和可见原生授权创建独立窗口。

`shutdown-menu131.png` 实际显示 Code 工作台和 `hello.txt=xj380dual130`，证明
第 130 轮保存文件的独立冷启动读回。随后 `shutdown-selected131.png` 显示原生
启动器，但选中的是“重启系统”；没有发送最终 Enter。运行器到达 1800 秒上限后
强制结束 QEMU，退出 -9，没有 QMP SHUTDOWN。操作之间存在长时间人工等待，
不能把整轮时长记作应用启动耗时。新编辑、终端执行、双窗口和关闭后重启均未验证。

停止后只读审计核对 3223 个原包文件和七个固定组件一致，源盘与准备基底未变。
`hello.txt` 仍为 `xj380dual130`，`a130` 仍为 `xj380checked130`。扩展文件继承
第 126 轮 PID 25 的报告；本轮扩展宿主 PID 22 只有启动日志，没有新探针完成证据。
shell 环境与 ptyHost 心跳超时仍可见。本轮 858 个内存样本中 813 个满足重读一致
条件，最低空闲样本为 873709568 字节，未记录分配失败；采样并非原子快照，也
不能证明捕获了真实峰值或报告修复解决了响应问题。

只读 fsck 返回 4，journal 需要恢复，存在孤儿 inode 和位图差异；异常盘未挂载、
修复或再次启动，`clean_shutdown_verified=false`。导出的完整停止盘位于 D 盘
`vs131-stopped-system.img`，SHA-256 为
`a4a8abd109e700c3a9590f8b37fa74b204e757217eca1c9ddb0beb423ac22728`，
与停止的 qcow2 虚拟磁盘比较一致。源盘、准备基底和写入层均保留。
完整停止盘压缩后流式解压哈希一致，另有 614 个证据文件逐个核对，归档至 D 盘
`vs131-memory-report-preserved/`，诊断目录有同名符号链接。重复分区副本仅在
逐字节匹配完整盘对应范围后释放，异常停止和 fsck 错误记录均保留。
状态见 `run131-continuation.json`；下一轮从已验证的干净准备基底建立独立写入层，
补充新扩展报告、编辑和终端、关闭后重启及正常关机验收。

第 132 轮复用哈希已核对的第 131 轮干净准备基底，建立独立空 qcow2 写入层，
没有使用第 131 轮异常停止盘。固定内核、原版 Code、其他六个组件及用户配置不变，
保持四核 KVM、6 GiB、无网卡及既有资源门槛。经普通登录、Run 和可见授权显示
工作台，冷读 `xj380dual130`，原生 Dock 最大化成功。两次编辑保存尝试、命令面板
快捷键和终端命令均没有可见效果；停止磁盘也没有新文本或 `a132`。继承的第 126 轮
扩展报告保持不变，不能记作本轮扩展通过。未请求第二窗口；关闭后仅打开 Run，
没有再次提交 Code 启动命令。

有界、非暂停的只读输入采样确认 Wayland 输入环已消费至 108/108，最近事件含
真实按键和焦点变化，键盘/指针均指向 surface 3，修饰键已回零。采样时服务输出和
Unix 两端队列均已读空、连接未关闭、会话无协议失败。这些非原子观察不能证明
Chromium 或 renderer 已处理按键，也没有定位输入停滞根因。应用日志记录扩展
PID 22 的 ready 超过 60 秒；稍后出现启动日志，但没有激活完成记录。shell 环境和
ptyHost 心跳超时仍存在。宿主后半轮可用内存下降，不能将所有延迟归因于单一因素。

原生 Dock 关闭后窗口消失，主 PID 5 及本轮所有已记录 fork PID 均有回收记录，
关闭后空闲样本为 5870391296 字节、最大块 512 MiB。全轮 679 个内存样本中 625 个
重读一致，最低一致空闲样本为 1157869568 字节，未记录分配失败；这仍不等于
完整 FD、共享页和进程资源回收验收。原生启动器选择“关机”后，观察器约
1460 秒结束，QMP 明确记录 `guest=true, reason=guest-shutdown`，QEMU 退出 0，
未强制终止。停止盘与写入层虚拟磁盘比较一致，只读 fsck 返回 0，superblock
state=1，journal 无需恢复；`clean_shutdown_verified=true`。

停止后核对 3223 个原包文件、七个固定组件、源盘和准备基底全部一致。完整停止盘
为 D 盘 `vs132-stopped-system.img`，SHA-256 为
`d3c9304423b7823f9bdf6f135e3893bb57e02b8ce6b6b99bc416ab5b8fb063fa`。
完整停止盘压缩后解压哈希一致，639 个证据文件逐个核对，归档为 D 盘
`vs132-desktop-resume-preserved/`，诊断目录有同名链接。重复分区仅在逐字节
匹配完整盘对应范围后释放，原盘、基底和写入层均保留。
逐项状态见 `run132-continuation.json` 和本轮 `post-stop-audit.json`；总体仍未通过。

2026-11-24 第 136 轮继续使用相同第 131 轮干净准备基底和全新 qcow2 写入层，
保持四核 KVM、6 GiB、无网卡、固定七个原生组件、原版应用及用户配置。
1800 秒观察预算保留，要求在 1200 秒前启动正常关机。此前第 134 轮虽有实际编辑，
保存的文本带重复后缀，最终被强制停止且只读 fsck 返回 4；第 135 轮 600 秒预算
结束时还没有激活已确认的关机项，强制停止后仍需 journal recovery。这两次失败
证据均保留，没有修复或把异常盘用于本轮启动。

普通登录、Run 和可见授权后，工作台显示旧文件。确认编辑器全文选区后，只输入
一次 `xj380edit136` 并保存；约 781 秒的复核截图显示完整文本及干净标签页。
首次立即截图仍只显示部分输入，复核前没有补发文本，因此不能把即时截图等同
事件处理完毕。集成终端执行 `printf xj380term136 > terminal136.txt`，资源管理器
显示新文件；随后 `cat terminal136.txt` 显示准确读回并返回 shell 提示符。
截图为 `editor-saved136-b.png`、`terminal136-a.png` 和 `terminal-readback136.png`。

约 933 秒发送 Ctrl+Shift+W 后，窗口消失，串口记录 Code 退出 0，主 PID 5 和
全部已记录 fork PID 均有回收日志。原生启动器截图确认选择“关机”，约 1050 秒
发送 Enter；QMP 记录 `guest=true, reason=guest-shutdown`，QEMU 退出 0，没有
强制终止。停止后 overlay 与 raw 导出比较一致，只读 fsck 返回 0、superblock
state=1、journal 无需恢复。磁盘 `hello.txt` 和 `terminal136.txt` 分别精确为
`xj380edit136`、`xj380term136`，3223 个原包文件、七个固定组件、源盘及只读基底
哈希均保持。未挂载、重放或修复磁盘。本轮不改生产源码，也没有替换原版应用。

扩展宿主 PID 22 仍错过 60 秒 ready 截止时间；随后才记录启动，关闭时退出 0，
没有本轮新激活报告。原报告仍是第 126 轮 PID 25，不能计为本轮扩展通过。
shell 环境解析和 ptyHost 心跳超时仍存在；无网卡的联网失败保留。475 个完整内存
样本中 400 个满足重读一致且 zone 锁空闲，最低为 591769600 字节，关闭后的最后
样本为 5870723072 字节、最大连续块 512 MiB。没有记录分配失败、page fault 或
panic。这些非原子样本和回收日志不能替代完整 FD/共享页资源验收。

完整停止盘 SHA-256 为
`85ef6e8929cce45e6bff325d8445a32907dc874cb65779a3ba0f82976ad79588`。
磁盘已复制、fsync 并重读校验后保存在 D 盘 `vs136-stopped-system.img`，原路径保留
符号链接。612 项证据（含三处原有字体缓存链接）归档到
`/mnt/d/xj380-vscode-evidence-20261124/vs136-desktop-input-preserved/`；临时副本仅在
逐份核对后改为归档引用。重复分区逐字节匹配完整盘后释放，C 盘逻辑产物减少
4095737856 字节，临时重复文件减少 115032710 字节；完整盘、只读基底及 overlay
均保留。清理收据为 `run136-storage-retention.json`。
原版启动参数仍含 `--no-sandbox`、`--disable-gpu` 和 `--disable-dev-shm-usage`；
没有据此声称应用沙箱、硬件加速或日常使用总体验收通过。逐项结果为诊断目录
`run136-post-stop-audit.json`；下一轮使用本次正常停止盘验证新文件冷启动重开，
并从可见工作台重启原版扩展宿主，区分首次启动超时和后续激活失败。

第 137 轮使用第 136 轮 clean 停止盘的全新写入层，七个组件和原版应用保持不变。
普通登录、Run 和可见授权后，`workbench137-c.png` 显示独立冷启动重开的
`hello.txt=xj380edit136`；资源管理器中也保留 `terminal136.txt`。终端显示的是
恢复的历史记录，本轮未执行新终端命令，不能把历史回显再次计为终端操作通过。

命令面板中输入并看到 `Developer: Restart Extension Host`，但首次扩展在约
789 秒自动打开了自己的报告；约 841 秒才发送 Enter。截图仍显示此前命令面板，
不能证明此时键盘焦点没有变化。报告编辑器随后出现未保存的新行，本轮未提交
保存。停止日志只有 PID 24 的首次启动与退出，没有第二宿主或重启证据，故
`extension_host_restart_verified=false`。后续应等待首次探针写入完成再测试重启。

本轮首次扩展实际完成：报告为 PID 24、`onStartupFinished`、
`startedAtUnixMs=1795515562008`，`readbackVerified` 和 `editorOpened` 均为 true，
工作区为 `file:///users/guiapp/project`。停止磁盘字节确认这两项标志，不能用画面中
尚未刷新的初版报告替代磁盘结果。shell 环境解析与 ptyHost 心跳超时仍存在，
扩展有无响应/恢复日志；AgentHost 还多次启动随后退出 127 的子进程。串口进程名
可能来自 vfork 继承，不能仅按 `copilot-runtime` 名称断言主运行库加载失败或把它
确定为延迟根因。无网卡下联网失败另行保留。

快捷键关闭没有可见结果，随后经原生 Dock 关闭窗口。主 PID 6 及全部已记录
fork PID 均有回收日志，扩展 PID 24 退出 0；完整 FD/共享页回收仍未验证。
原生启动器选择“关机”后约 1296 秒收到 QMP guest-shutdown，QEMU 退出 0，无
强制停止；串口有 S5 preparation 和 ext4 clean，fsck 返回 0、state=1、journal
无需恢复。3223 个原包文件、七个组件及第 136 轮源盘哈希保持；保存文本和终端
文件字节未变。停止盘 SHA-256 为
`459474d083158767ae9caafc8ea0e115bd74d5f373a4c3c853abadf05d8afb26`。

599 个内存样本中 598 个完整、495 个重读一致且锁空闲，最低此类样本为
679346176 字节，关闭后最后样本为 5870661632 字节、最大连续块 512 MiB。
没有记录分配失败或内核故障。宿主 MemAvailable 最低 330560 KiB，同时 SwapFree
仍至少 6057316 KiB；运行器的双条件保护未触发。线程/FD 采样不暂停 CPU，也不写
来宾内存；它们不能单独证明死锁或排除宿主压力。逐项审计见
`run137-post-stop-audit.json`，总体仍为 `vscode_acceptance=false`。

第 137 轮完整停止盘已复制、fsync 并重读核对，保存在 D 盘
`vs137-stopped-system.img`，C 盘原路径保留为链接。670 项证据逐份核对后归档到
`/mnt/d/xj380-vscode-evidence-20261124/vs137-cold-reopen-extension-preserved/`。
重复分区逐字节匹配完整盘对应范围后释放，C 盘逻辑产物减少 4095737856 字节，
临时重复文件减少 139698857 字节；完整盘、源盘及 overlay 均保留。清理收据为
`run137-storage-retention.json`。第 138 轮准备使用第 136 轮正常停止盘的新写入层，
先等待首次扩展报告的两项完成标志，再从可见命令面板重启扩展宿主，避免恢复
第 137 轮未保存的报告缓冲区干扰焦点；准备脚本本身不代表该项已经通过。

第 138 轮从第 136 轮 clean 停止盘建立全新写入层，保持相同七个固定组件、原版
应用、用户配置、四核 KVM、6 GiB 和无网卡。普通登录、Run 与可见授权后，工作台
重新显示 `hello.txt=xj380edit136` 和 `terminal136.txt`；终端仍是恢复的历史，本轮
没有提交新终端命令。首次扩展报告 PID 23、`startedAtUnixMs=1795517238261`，
两项完成标志均为 true；`activation138-c.png` 已同时显示这些字段和干净标签页。

在首次报告完成后才打开命令面板，完整选中 `Developer: Restart Extension Host`
的截图为 `restart-selected138-b.png`；约 761.368 秒只发送一次确认 Enter。
这次重启确实生效，旧 PID 23 正常退出并回收，新 PID 127 启动。停止日志给出：

| 2026-11-24 来宾日志时间 | 事件 |
| --- | --- |
| 10:52:01.119 | 旧宿主收到 renderer 的 terminate 消息 |
| 10:52:13.817 | renderer 记录启动本地宿主 PID 127 |
| 10:53:12.971 | renderer 报告 ready-message 握手超时；错误文案不能区分两次等待 |
| 10:54:23.318 | 新宿主写入自己的 started 日志 |
| 10:58:23.611 | 新宿主退出 0 |

PID 127 没有任何扩展激活记录，停止盘报告仍是本轮首次 PID 23，故
`extension_host_process_restarted=true`、`extension_host_restart_verified=false`。
两个启动日志之间的 129.501 秒不是已经定位的单一代码阶段耗时。只读核对原版
打包脚本发现，宿主 started 日志位于取得 renderer 初始化数据、建立 RPC 和基础
服务之后；不能将该间隔直接称为 ELF 加载时间，也不能用它证明整个期间都未运行
JavaScript。renderer 的本地 `_performHandshake` 在等待 Ready（字节 2）时启动
60 秒计时器，收到后清除；异步生成初始化数据后，发送 JSON 前再次启动相同计时器，
收到 Initialized（字节 1）后清除并完成。两次超时使用同一条 ready-message 错误，
因此现有日志不能区分是哪一次等待超时，也不能断言 renderer 未收到首个 Ready。
下一步应分别测量脚本启动、传输建立和握手，保留原程序和原有期限。

重启后通过鼠标切换 `hello.txt`，约 1078 秒截图再次显示正确文本
（`editor-after-restart138-b.png`），证明窗口仍能处理切换操作；这不替代新宿主探针。
约 1143.736 秒发送 Ctrl+Shift+W 开始正常关闭，窗口随后消失，主 PID 5 和全部
已记录 fork PID 均有回收日志。约 1211.521 秒才打开原生启动器，1249.267 秒截图
确认选中“关机”，1293.757 秒按 Enter；不能把启动器这些动作写成 1200 秒前完成。
QMP 记录 guest-shutdown，QEMU 退出 0，无强制停止；串口有 S5 preparation，
只读 fsck 为 0、state=1、journal 无需恢复。没有挂载、重放或修复磁盘。

601 个完整来宾内存样本中，453 个满足重读一致且 zone 锁空闲；最低此类样本为
809828352 字节，最后样本为 5869359104 字节、最大块 512 MiB。没有记录分配失败
或内核故障。宿主 MemAvailable 最低 1097944 KiB、SwapFree 最低 6297760 KiB，
所有样本的 QEMU VmSwap 均为 0；这些数据仍不能排除宿主 CPU/I/O 争用。输入环和
Unix 通道一次采样均已读空，不能据此认定应用处理完成或排除显示迟滞。

3223 个原包文件、七个固定组件、源盘及基底哈希全部保持，保存文件字节不变。
完整停止盘 SHA-256 为
`4b08095f1c46d3f6c863bf8cd0e40a86e4b82c619dbeda6fb07d8d7dd59dadc2`，
复制、fsync 并重读核对后保存在 D 盘 `vs138-stopped-system.img`。680 项证据归档为
`/mnt/d/xj380-vscode-evidence-20261124/vs138-extension-restart-preserved/`。
逐字节核对重复分区后，C 盘逻辑产物减少 4095737856 字节，临时重复文件减少
162834792 字节；原盘、基底及写入层均保留。审计、清理收据和续接状态分别为
`run138-post-stop-audit.json`、`run138-storage-retention.json`、`run138-continuation.json`。
原版脚本的阶段顺序、对应文件哈希和解释边界另存
`run138-ready-handshake-analysis.json`。本轮没有修改生产源码或原版应用，总体验收仍为 false。

第 139 轮用同一固定内核、图形模块和原版 Code ELF，建立四核 KVM、2 GiB、无网卡
的隔离诊断。原创测试脚本通过 Code 的 Node 模式加载原包 `bootstrap-fork.js` 与
`extensionHostProcess.js`，配置原包英文 NLS 文件，使用宿主脚本已有的 Unix pipe
传输分支，校验首个 Ready（字节 2）后发送原版 Terminate（字节 3）。不发送
renderer 初始化数据，不执行扩展，也没有覆盖桌面 utility process 的 MessagePort。

同一运行器的 Linux 宿主对照，两次到首个 Ready 为 1024.104、868.467 ms；XJ380
来宾为 4484.026、4275.785 ms，四项 Ready/正常退出检查均通过。来宾同步 `spawn()`
调用分别为 2148.229、1997.107 ms，连接事件至 Ready 约 3.162、3.002 ms，
Terminate 提交至退出约 86.555、88.292 ms。10 ms 父进程计时器的最大迟滞约
2146.699、1987.683 ms，包含同步创建子进程的停顿，不能作为稳态事件循环延迟。
这些仅是低负载、不同传输路径的两次观测，不能排除桌面负载下的启动迟滞或把
第 138 轮的 129.501 秒间隔归因于 MessagePort；Initialized、RPC 和扩展初始化仍待测量。

两个子 PID 3、4 及父 PID 2 均有正常回收记录，来宾 S5 关机、QEMU 退出 0。
停止盘只读 fsck 为 0，文件系统 state=1、无需日志恢复；全部 3223 个原包文件、
固定内核及图形模块均匹配。详细阶段事件、完整结果及审计位于
`continued-desktop-20261122/extension-bootstrap139/measurement/` 与该轮
`post-stop-audit.json`。默认关闭的新诊断选项为 `--vscode-extension-bootstrap`；
本轮没有修改生产源码或原版应用，总体验收仍为 false。

第 140 轮保持第 136 轮 clean 停止盘、七个固定组件、四核 KVM、6 GiB 和无网卡，
仅在普通 Run 命令加入原版 `--prof-v8-extensions`。普通登录、Run 和可见授权后
显示工作台，冷读 `hello.txt=xj380edit136`；本轮没有新的保存或终端命令。
扩展结果仍为第 136 轮 PID 25、`startedAtUnixMs=1795451371893` 的继承报告，
不能把报告中的 true 计为本轮激活。未提交扩展宿主重启命令；用户要求紧急清理
磁盘后，优先通过窗口快捷键关闭应用，再经原生启动器选择关机。

QMP 记录 guest-shutdown，QEMU 退出 0，串口有 S5 preparation；只读 fsck 为 0，
state=1、journal 无需恢复。主 PID 5 和全部已记录 fork PID 均有回收日志，未记录
分配失败或内核故障；这些不代替完整 FD/共享页资源账本。3223 个原包文件、七个
组件、源盘和只读基底均保持哈希一致。完整停止盘位于 D 盘
`vs140-stopped-system.img`，SHA-256 为
`14fd3868fa1f21b7ca7b667667bf0c195853e6c706c06e3220e31a36ecf66dea`。
662 项证据归档为 `vs140-extension-profile-preserved/`；重复分区经完整盘对应范围
逐字节比较后释放。审计和续接状态为 `run140-post-stop-audit.json`、
`run140-continuation.json`，总体验收仍为 false。

第 140 轮原先只检查导出的 HOME，没有取得采样文件。随后对完整停止盘作只读
遍历，检查 5792 个条目和 1187 个目录，仍未发现 V8 isolate 日志或 CPU profile；
没有挂载或修改磁盘，因此不能写成已经采集到扩展性能数据。原包 `out/main.js`
实际导入同目录 `mainImpl.js`，没有猜测路径中的 `vs/code/electron-main/main.js`。
已按实际文件核对：renderer 将 `--prof-v8-extensions` 转为 utility process 的
`execArgv: ['--prof', ...]`；主进程还会把自身 `js-flags` switch 转发给 utility
process。文件哈希和精确字符位置保存为
`profile-location140/original-profiler-launch-excerpts.json`。

后续 Linux 宿主隔离对照使用同一原版 Electron ELF 和原始配套数据文件，加载
独立原创诊断 main/child，而不是替换 VS Code 文件或作为桌面验收。四个短时子进程
均完成计算并正常退出：无采样参数及直接 `--prof` 均无日志，`--js-flags=--prof`
产生一份日志；通过 `--js-flags` 指定 10000 微秒间隔和绝对输出路径也产生一份
日志。首个沙箱内尝试在本地 IPC 初始化时因 EPERM 退出，未执行工作负载；批准后
执行的本机对照通过。这证明本机相同 Electron 的直接 `--prof` 路径没有开启采样，
与第 140 轮缺失文件一致，但仍不代替 XJ380 来宾的采样验证。

同一可执行文件内置的 `--prof-process` 还存在工具版本差异：处理对照日志时虽
返回 0，却输出 unknown code state，33 个样本中 29 个未归类。实际 V8 版本为
`15.0.245.31-electron.0`；该版本上游
[`CodeKindToMarker`](https://raw.githubusercontent.com/v8/v8/15.0.245.31/src/objects/code-kind.cc)
将 OSR 标为 `o+`/`o*`，而
[`Profile.parseState`](https://raw.githubusercontent.com/v8/v8/15.0.245.31/tools/profile.mjs)
将其分别归入与 `+`/`*` 相同的层级。本地原创离线适配只在副本中移除这类
code-creation 状态前缀，保留原始日志、全部地址/时间/函数名及逐字节一致的 tick
记录。四条状态记录适配后，原版处理器无 stderr，33 个样本全部归类；29 个落在
已知诊断脚本的计算中。详细对照、原始/适配哈希和处理输出在
`utility-profile141/host-comparison/`，此结果仅验证诊断链路。

第 141 轮从第 136 轮 clean 停止盘建立内容比较一致的空 qcow2 写入层，满足既定
资源门槛后，通过普通登录、Run 和可见文件授权启动了原版 VS Code。准备命令曾长达
301 字符，超过原生输入框的 255 字符限制；缩短到 246 字符后，又发现固定
`elfrun.elf` 仅按空格/制表符分词，单引号和双引号均不参与解析。串口中的两个字面
参数以及编辑器中名为 `'--js-flags=--prof` 的标签页共同证明，带空格的采样开关
没有按一个参数传入。当前工作树已采用其他解析器，不能用其源码替代固定二进制的
行为证据；反汇编保存在 `frozen-elfrun-argument-parser.txt`。因此第 141 轮不是
有效采样对照，未把请求开启采样记成已开启。停止盘 HOME 的默认日志枚举也为零。

该轮在约 1063 秒正常关机，QEMU 返回 0，QMP 记录 `guest-shutdown`，只读 fsck
返回 0，文件系统 clean 且无需日志恢复。3,223 个原版文件及七个固定组件均未变化；
上轮保存的文本和终端输出仍在。扩展宿主 PID 23 有启动和正常退出记录，但 ready
仍超时，报告仍为旧 PID 25 的旧时间戳；未尝试把它算成本轮激活或重启成功。
审计为 `run141-post-stop-audit.json`，总体验收仍为 false。

第 142 轮使用同一 clean 基线和固定组件，通过普通登录、Run 和可见文件授权，以
不含空格的单个 `--js-flags=--prof` 参数启动原版程序；命令为 213 字符，十个实际
参数均与预期一致，不依赖引号处理，不改原版程序或其期限。来宾中观察到采样线程，
停止盘枚举出五份原始 V8 日志，版本均为 15.0.245.31-electron.0、声明间隔均为
1000 微秒；其中四份有 tick，PID 22 的一份为零 tick，因此未宣称全部采样输出已
通过完整性检查，也不能用 PID 14 继承的 zygote 参数判定其当前角色。

该轮仍停留在加载骨架，未进入可用工作台，没有本轮新的扩展报告，未尝试扩展重启。
提交普通关闭快捷键后，又点击原生 dock 的“关闭”；随后窗口消失、主 PID 5 释放，
两次关闭请求的各自作用没有隔离。通过原生启动器“关机”于约 1228 秒正常结束，
QEMU 返回 0，QMP 为 `guest-shutdown`，只读 fsck 返回 0，文件系统 clean 且无需
日志恢复。3,223 个原版文件及七个固定组件未变；采样开销未量化，启动时间不能
直接代表未采样性能。审计为 `run142-post-stop-audit.json`，续接为
`run142-continuation.json`，总体验收仍为 false。

第 127 轮准备已将 ELF 主程序和解释器改为有界分块读取：`ElfImageReader`
保留首个读取错误，VFS 引用覆盖完整加载过程，程序头表在校验后保留，PT_LOAD
通过 64 KiB 缓冲区和显式目标页目录复制。ABI note、旧 `xapi_start` 判别、原生
映射权限与错误回收保持原有规则；EPF 仍走自己的完整缓冲区验证路径。先精确读取
四字节 magic，再选择读取策略，避免对超大 EPF 提前预读或分配。没有修改原版 Code。

生产代码 ASan/UBSan 回归通过：ELF loader 1 项、native rtld 10 项、environment
7 项。224001272 字节夹具在最大连续块限制 128 MiB 时仍能加载，覆盖多块传输、
远偏移末端段、未对齐段、BSS，以及传输中途短读/EACCES；旧完整读取路径在同一
限制下返回 ENOMEM。记录到最大单次 VFS 读取 65536 字节、最大物理分配请求一页，
原生失败映射和未发布 Linux 地址空间回收检查通过。当前沙箱不支持 LeakSanitizer，
该项关闭，ASan/UBSan 保持启用。集成 `./ninja -f build.ninja all -j2` 已通过；
先前构建退出 143 后续完，两个日志均保留。

本轮固定集成内核 SHA-256 为
`b64413b16633ada4a21a936c2a22076ded6073f1070bc6ac94c49e16de3760e6`。
它还包含共享工作区已有改动，不能称为相对第 126 轮只改两个源码文件的二进制对照。
实现差异、逐文件哈希、测试及构建日志位于
`out/vscode/diagnostics/continued-desktop-20261122/elf-stream127*`。
第 127 轮真实桌面复验已结束。保持四核 KVM、6 GiB、无网卡，从第 126 轮干净盘
克隆，仅更新集成内核及 EFI 内核绑定，其余六个固定组件、原版 Code 和用户配置不变。
普通登录、Run 和可见授权后显示工作台，冷读 `hello.txt=xj380edit125`，实际编辑保存
为 `xj380stream127`；终端执行 `printf xj380stream127 > a127`、`cat a127` 并返回提示符。
首扩展 PID 25 的新报告读回和打开编辑器均为 true。经 Dock 关闭后主 PID 5 回收，
空闲恢复约 5.47 GiB，但 PID 72、73 当时未见回收记录。

同次开机内，经普通 Run 和可见授权再次启动成功：新主 PID 254 显示工作台，重开
`hello.txt` 为 `xj380stream127`，原生 Dock 最大化成功，新扩展 PID 273、
`startedAtUnixMs=1795456345908` 的报告两项标志均为 true。此时最大连续块是
512 MiB，未复现第 126 轮关闭后的 128 MiB 条件，不能声称碎片场景已全部通过。

随后 Ctrl+Shift+N 创建了第二个原生窗口，但始终停在黑色加载占位。只读内存样本
显示空闲页最终归零，串口累计 17194 次分配失败。两个窗口的 Dock 关闭没有完成，
普通关机启动器没有显示；一次标准 ACPI 电源按钮请求产生 QMP POWERDOWN，未产生
SHUTDOWN。观察器达到 2400 秒上限后强制终止 QEMU，退出状态 -9。不能记作正常关机。
输入与画面延迟、shell 环境超时、ptyHost 心跳超时和辅助进程 1/127 退出仍存在。
CPU RIP 采样只定位到 `hpet_read_counter`，没有 OOM 调用栈，不能将停滞归因于某一调用点。

停止后只读审计确认 3223 个原包文件、七个固定组件及第 126 轮源盘均哈希一致，
`hello.txt`、`a127` 和新扩展报告字节正确。只读 fsck 为 0，但 journal 仍需恢复，
`clean_shutdown_verified=false`；本轮未挂载、修复或重启异常盘。
完整盘压缩归档已解压核对 SHA-256，708 个证据文件逐个核对，目录为
`out/vscode/diagnostics/continued-desktop-20261122/vs127-elf-stream-preserved/`。
下一轮从第 126 轮干净盘重新克隆，不把第 127 轮异常盘当作正常基线。

2026-11-24（Asia/Shanghai）第 126 轮精确克隆第 125 轮干净停止盘，保持固定内核
`6e9e2588…`、四核 KVM、6 GiB、无网卡、原版应用、用户配置和全部原生组件。
普通登录、Run 与可见授权后启动，`hello.txt` 实际重开为 `xj380edit125`。
新的扩展报告为 PID 25、`onStartupFinished`、`startedAtUnixMs=1795451371893`，
读回和打开编辑器均成功。第二窗口显示工作台，客户端最大化成功，但扩展宿主
PID 219、240 异常退出，并出现 60 秒 ready 超时；另有文件观察辅助进程失败。
关闭第二窗口后，首窗口终端执行 `printf xj380after126 > a126` 并返回提示符。

本轮得到 785 个完整的只读 HMP 内存样本。固定内核 DWARF 验证了 zone 布局，
记录三个 zone 的空闲页、各阶链表头和 kernel heap 映射大小；每次读完释放 monitor。
采样不暂停 CPU、不写来宾内存，在 UI helper 执行期间暂停，因此不构成原子快照，
也不保证捕获最短峰值。`observed_seconds` 是观察器最近的五秒检查点，精确关联
应使用 `host_ns`。全程 kernel heap 映射为 256 MiB。

| 第 126 轮阶段 | 空闲物理内存 | 最大连续块 | 结果 |
| --- | --- | --- | --- |
| 冷启动早期 | 约 5643 MiB | 1024 MiB | 无分配失败 |
| 双窗口首次失败前后 | 约 439 → 267 MiB | 128 MiB | `/proc/self/exe` 返回 `-ENOMEM` |
| 双窗口高峰 | 重读一致且观察到锁空闲的最低样本约 67 MiB | 32 MiB | 总量压力也存在；另一个计数变化中的样本约 1 MiB，不能作精确最低值 |
| 两窗口关闭并回收后 | 约 5601 MiB | 128 MiB | PID 5 和全部 256 个 fork PID 有回收日志 |
| 同一次启动内经普通入口重新启动 Code | 失败前后约 5596 → 5594 MiB | 128 MiB | `/apps/vscode/code` 返回 `-ENOMEM`，原生弹窗显示“无法打开应用程序” |

最后一次失败发生时总量充足，直接验证完整 ELF 缓冲区对连续物理块的依赖。
224001272 字节的原版 Code 仍要求 256 MiB buddy 块；此前双窗口阶段还存在
普通 fork 私有页复制、旧映像与新 exec 映像并存的总量峰值。因此下一步优先设计
有界分段读取的 ELF 加载，保留解释器、ABI 判别、原生 ELF/EPF 校验、授权与错误回收；
不能直接换成同样巨大的 kernel heap 分配，也不能据此宣称 fork 峰值已解决。
最大块未恢复还需要区分仍存活的缓存/服务页与分配器合并问题，不能仅凭这些样本
判定具体泄漏或全局 buddy 错误。本轮没有修改内核或应用。

从可见启动器正常关机，QMP 时间为 2026-11-23 16:48:54 UTC（11 月 24 日
00:48:54 +08:00），观察器与 QEMU 退出 0，无强制终止。只读 fsck 为 0，
superblock state 为 1，journal 无需恢复。停止盘 `a126` 精确为 `xj380after126`，
3223 个原包文件、7 个固定组件与源盘哈希均一致。停止盘 SHA-256 为
`01411ce8611a28225598b4329878b0a405f1fe4239cd4b568395ec903442777a`。
证据位于 `out/vscode/diagnostics/continued-desktop-20261122/vs126-memory-preserved/`，
完整停止盘压缩后已流式解压校验，573 个证据文件逐一核对；原始完整盘保留，
仅在逐块确认一致后释放了重复分区副本。
其中 `memory-analysis.json`、`guest-memory.jsonl`、`manual-validation.json`、
`post-stop-audit.json` 和 `relaunch126-result.png` 保留失败区间及停止盘核对结果。
本轮累计五次分配失败（双窗口四次、再次启动一次），总体仍为
`vscode_acceptance=false`；原参数仍关闭沙箱与 GPU，不能宣称这两项已完成。

2026-11-23 至 2026-11-24（Asia/Shanghai）第 125 轮从第 120 轮干净源盘冷启动，
采用与第 124 轮相同的固定内核 `6e9e2588…`，四核 KVM、6 GiB、`-nic none`，
保留用户配置和原 Wayland、graphics、login、desktop、launcher。经普通登录、
Run 和可见原生授权进入原版工作台；没有私有页面助手、输入追踪或 GDB 暂停。
应用参数仍包含 `--no-sandbox`、`--disable-gpu`，不代表 Linux 沙箱或硬件加速已通过。

本轮重开 `hello.txt` 的旧内容 `xj380edit120`，实际编辑保存为 `xj380edit125`。
新扩展报告为 PID 22、`onStartupFinished`、时间戳 `1795448521026`，
`readbackVerified` 与 `editorOpened` 均为 true；与继承的 PID 25 旧报告明确区分。
终端执行 `printf xj380tty125 > t125` 后返回提示符，项目文件树也出现新文件。
原生 Dock 最大化、客户端还原以及 Code 与 Run 双向 Alt+Tab 均有截图。

Ctrl+Shift+N 创建了第二个独立原生窗口并显示工作台，但启动过程中出现四次
`Failed to allocate memory!!!`，包括 `/proc/self/exe` 的 `ret=-12`；第二窗口的
扩展宿主 PID 257、278 异常退出并被应用尝试重启。因此双窗口仅有创建、显示和
关闭证据，不能计为完整通过。通过可见 Dock 菜单关闭第二窗口后，首窗口仍能执行
`printf xj380after125 > a125` 并返回提示符。随后同样经可见 Dock 菜单关闭主窗口；
主进程 PID 5 与全部 283 个已记录 fork PID 均有回收日志，首扩展宿主退出 0。
这些日志不等于已经计量全部 FD 和共享页。启动时 shell 环境解析超时、ptyHost
心跳超时，以及 Copilot 辅助进程反复退出 127 仍存在，不能宣称稳定性通过。

在超时前从原生启动器选择关机；2026-11-24 00:01:59 +08:00 的 QMP 事件为
`guest-shutdown`，QEMU 与观察器退出 0，没有强制终止。只读 fsck 为 0，
superblock state 为 1，journal 无需恢复。停止盘的 `hello.txt`、`t125`、`a125`
分别精确为 `xj380edit125`、`xj380tty125`、`xj380after125`；扩展报告再次通过核对。
3223 个原包文件、7 个固定组件和源盘哈希均一致。停止盘 SHA-256 为
`55229e9b6f34dd48c5fd78277911370ce31133f5e6d6cee40d5a14ac763e0888`。

完整停止盘以 `system.img.gz` 保全，解压流哈希与原盘一致，另有 553 个证据文件
逐一校验；原始停止盘仍保留在 `/tmp/xj380-vs125-kvm-waitid/`。归档和独立审计为
`out/vscode/diagnostics/continued-desktop-20261122/vs125-kvm-waitid-preserved/` 下的
`preservation-manifest.json`、`post-stop-audit.json`。总体仍为 `vscode_acceptance=false`。
后续重点为双窗口内存峰值与启动延迟，不能靠提高内存、延长应用超时或限制实例数
替代根因验证。

静态检查发现 `read_vfs_file` 会为完整 ELF 调用 `alloc_frames(pages)`。本轮原版
Code 大小为 224001272 字节，按 buddy 规则需要 256 MiB 连续物理块；普通 fork
的 `copy_private_user_tables` 还会逐页复制私有映射。这是需要实测的内存压力来源，
尚不能据此认定失败源于碎片而非总量耗尽。下一轮应固定同一组件，在单窗口、
第二窗口启动和显式退出阶段记录物理空闲页、可用 buddy 阶数及进程映射计数。
具体记录见归档中的 `memory-next-check.json`。停止盘的重复分区文件仅在与完整盘
对应范围逐块一致后释放，原始完整盘与压缩归档保留，详情见 `storage-retention.json`。

冷启动运行器现在同时检查 ext4 clean 状态和 journal recovery 位，避免把只读 fsck
返回 0 的脏盘当作干净源盘；中间分区仅在与完整镜像对应字节逐块一致后才释放。
相关 12 项测试通过，并用第 120 轮干净盘、第 124 轮待恢复盘验证接受和拒绝行为。

2026-11-23 第 124 轮采用固定内核
`6e9e25887184dbc17c704c2754b48f678fcaecb5dba779f546a2ce7db5e9d598`、
四核 TCG、6 GiB 和 `-nic none`，经普通登录、Run 与原生授权进入原版工作台。
`after-escape.png`、`hello-double-click.png` 和 `file-menu.png` 分别保留工作台、
原始 `hello.txt` 和新建 Untitled 缓冲区。预启动项目没有扩展报告；停止盘的新报告
为 PID 23、`onStartupFinished`、`1795444892268`，`readbackVerified` 与
`editorOpened` 均为 true，表明本地扩展完成了读回和打开编辑器。

本轮手工编辑保存及终端执行没有通过。停止盘 `hello.txt` 仍为
`XJ380 ordinary desktop file\n`。控制器完成仅表示向 QEMU 交付了动作，
不能证明来宾已经处理；即时截图曾落后于 Ctrl+N 和 Alt+F，之后的文字输入发生在
File 菜单仍可见时。后续操作必须等待并复查实际画面及焦点，不能因即时截图未变化
就叠加补偿按键；Win 键使用已验证的 `meta_l`，本轮 `meta-r` 尝试不算 Win+R 证据。

Code 日志包含 `onBeforeShutdown`、`onWillShutdown` 和扩展宿主收到 renderer
终止消息、以 0 退出的记录，串口记录主进程 PID 5 回收。34 个 fork PID（7–40）
均有对应回收记录，未出现未知 syscall 247；这不证明全部 FD、共享页或任意并发场景
已经完成回收。窗口消失的具体触发动作未确定，不计为已复现崩溃或已完成显式关闭
验收。启动阶段辅助 code 进程仍有 1、1、127 的退出码；shell 环境解析超时和扩展
宿主间歇无响应仍存在。

观察器在 4200 秒上限终止 QEMU，`forced_qemu_exit=-9`，无 QMP SHUTDOWN；
桌面关机未完成。只读 fsck 返回 0，但 journal 仍需恢复，不能视为干净关机盘。
保留停止盘，不重放 journal、不修复、不作为下一轮干净源盘。217 个保全文件逐一
校验复制哈希；停止盘的 3223 个原包文件与 7 个固定组件校验一致。原始运行器结果
保持不变，独立审计为
`out/vscode/diagnostics/continued-desktop-20261122/vs124-waitid-preserved/post-stop-audit.json`；
同目录保留镜像、截图、操作记录、应用日志及 `preservation-manifest.json`。
总体状态仍为 `vscode_acceptance=false`。下一轮应从已验证的干净源盘开始，为可见
状态确认和正常关机预留时间，再依次验证编辑保存、终端和退出后的资源计数。

2026-11-23 第 120 轮接续核对：第 119 轮实际在 3600 秒期限后被观察器终止，
仅登录并打开 Run，没有输入 Code 命令。其内核为 `e9cd20a9...`，与交接摘要的
vfork 固定内核不符，不能计为应用启动失败或 vfork 修复后的桌面验收。
元数据审计为 `out/vscode/diagnostics/continued-desktop-20261122/vfork-completion/desktop119-interruption.json`。

第 120 轮从正常关机的 `cold-110` 源盘克隆，明确使用保留的内核
`e2d03e91d0d13e719e088866f7a96994fb326776b4c5ce5de5d49cd7b7ec74bc`
与原固定 Wayland 服务；四核 TCG、6 GiB、无虚拟网卡，保留 `code-data109` 和
默认扩展。普通登录、Run 的 9 个参数、可见原生 NV 授权、原版工作台及 Dock
最大化/重新布局均已观察。编辑器保存 `xj380edit120`；新扩展宿主 PID 25 的
命令激活报告时间为 `1795435637157`，`readbackVerified` 和 `editorOpened`
均为 true，并在编辑器中可见。没有私有页面助手、应用文件修改或输入追踪。

终端虽完整回显 `printf xj380tty120 > t120`，回车及重新聚焦未得到执行证据，
停止盘不存在 `t120`。扩展打开报告可能改变焦点，不能把第一次回车直接计为
终端收到输入；后续命令面板操作和 CSD 关闭也未完成。Code 主线程样本停在
ppoll，多个辅助进程停在 epoll；这些非原子历史栈仅是定位线索。没有通过修改
超时、限制实例或强制结束进程来算作通过。

关闭前完整快照包含 227 个进程，其中 Copilot PID 26 有 207 个 ZOMBIE 子进程。
串口重复报告 syscall 247 未实现；Linux x86_64 的该编号为 waitid，当前分发表
也没有该实现。Copilot 的 68 线程等待样本未见 vfork 完成等待栈；不能由此证明
所有并发 vfork 问题已消失，也不能认定 waitid 是全部卡顿的根因。下一步应独立
验证 waitid 退出/观察/回收语义，并检查实际 IPC 就绪通知和输入停滞。

新增的 `waitid` syscall 实现 P_PID/P_PGID/P_ALL 退出选择、WNOHANG、WNOWAIT、
Linux 128 字节 siginfo 和子进程 rusage；独占 PCB claim、描述符清理就绪门槛和
用户地址复制沿用 wait4 回收路径。暂停/继续状态未被内核保留，当前显式返回
EOPNOTSUPP，避免伪造状态。Linux x86_64 原始 syscall 探针在宿主通过 9 组检查；
固定旧内核负向对照仍记录 `Unknown syscall index: 247`。新内核完整构建通过，
独立来宾验收及桌面回归仍待完成。

首次以新 handler 构建的来宾也报告了 `Unknown syscall index: 247`。检查 Ninja
图后确认生产 dispatcher 是 `special/syscall.cpp`，而首次修改只触及未参与该构建的
`OpenXJ380/kernel/syscall/syscall.cpp`。将名称和参数寄存器分发补到生产文件后，
完整重建内核，核对 `out/special/syscall.o` 含 `waitid` 名称并确认内核链接了
`sys_waitid`。固定内核 SHA-256 为
`9d11417985f88d4d4ed90c7c5e2d92bfd27488b7848afd6d3a325b9fdc323b55`。
独立 Linux x86_64 探针（SHA-256 `446ca928f0943bbc96de94929873347221cca176c95dd790dc409ba81e758dae`）
的单核和四核 TCG 来宾都通过 9 组检查，包括 WNOWAIT 重复观察、退出/信号状态、
rusage、错误地址、进程组筛选和 P_ALL 多子进程回收。两次 QEMU 都退出 0，串口
包含完整 `WAITID_PASS cases=9`、S5 准备和 EXT4 power cleanup 记录。宿主生产代码
测试 `test_waitid`、`test_wait4_sleep`、`test_collection_reaper_lifetime` 和
`test_fd_lifetime` 通过，ASan/UBSan 启用；该环境的 LeakSanitizer 不支持 ptrace，
因此 waitid 宿主夹具使用显式状态断言并关闭 LSan。
首次失败镜像不是新内核通过证据；对应日志留在
`out/vscode/diagnostics/continued-desktop-20261122/waitid/after-4/`。

原生控制中心仍可操作，退出它后通过原生启动器选择关机。约 1934 秒时 QMP
记录 `guest-shutdown`，QEMU 和前台观察器退出 0，无强制终止。停止盘 3223 个
原包文件、7 个固定组件和源盘哈希一致，编辑与新扩展报告字节通过；只读 fsck
为 0，文件系统 clean、无需日志恢复。串口未留下 S5/EXT4 清理字符串，因此
关机判断依据为 QMP、退出码及停止盘状态。本轮没有完成 Code 独立退出、资源
回收或终端验收。审计为 `out/vscode/diagnostics/continued-desktop-20261122/desktop120-post-stop-audit.json`，
本机运行记录为 `/home/guoqifish/xj380-vscode-diagnostics/vs120/`。

2026-11-23 的通知等待修复已通过完整默认构建。poll/epoll 在扫描前取得静态
generation，释放 FD/watch 快照后按内核字等待，避免已覆盖 IPC 提供者每毫秒重扫。
Unix stream/seqpacket、eventfd、inotify、pipe、嵌套 epoll、epoll_ctl 和 FD 移除
均在状态变化后通知；未知设备保留 1 ms 路径。内核字与用户 futex 使用独立键空间，
保留原有退出清理和取消协议；有限等待使用原始绝对截止时间。没有修改应用超时、
时钟源、进程/线程 ABI 或原版程序包，也没有增加应用实例限制。

固定内核 SHA-256 为
`edb6b6bc4ceba3df40c8296d581a3f864f89d092c7ead7ed4ab0306c44891563`。
宿主生产代码测试覆盖丢失唤醒、广播、命名空间隔离、取消、分配失败、超时及
提供者锁边界；ASan/UBSan 通过，环境不支持 LSan，另有显式分配/等待记录账本。
四核 KVM 的通知等待 5 项、Unix IPC 25 项、原版 Electron 事件循环 4 项、
GLib 4 项和管道信号 4 项共 42 项通过，五个来宾均正常关机。
通知探针使生产者保持存活至确认，避免进程退出通知掩盖遗漏。证据在
`out/vscode/diagnostics/continued-desktop-20261122/readiness-events/`。
这些结果证明独立回归通过；普通 Code 的终端、扩展和退出仍需合并复验。

第 107 轮使用该默认内核、固定第 88 轮服务和 6 GiB 四核 KVM，从干净第 85 轮
源盘及新 `code-data107` 经普通登录、Run 和原生 NV 授权进入工作台，Dock 最大化
和重新排版可见。本地扩展宿主 PID 24 实际激活测试扩展；新报告时间为
`1795371249975`，`readbackVerified`、`editorOpened` 均为 true，编辑器与停止磁盘
字节一致。终端出现真实 `sh-5.3$` 提示符，但输入文本尚未确认回显，未发送 Enter，
没有终端输出文件。shell 环境解析和 ptyHost 心跳仍报告超时，不能声称迟滞已修复。

观察器在约 663 秒收到 Codex 父进程的 SIGTERM，早于配置的 900 秒期限；发送者
身份确定，原因仍未知，没有相应的安全或自动批准拒绝消息。没有发送 CSD 关闭、
原生启动器关机请求。观察器遵从取消并回收自有 QEMU，输入会话也已退出。停止后
3223 个原包文件、8 个固定组件与源盘哈希不变；只读 fsck 为 0，仍需日志恢复，
没有 S5/EXT4 清理证据。保留这张中断盘，不回放、修复或复用。审计为
`out/vscode/diagnostics/continued-desktop-20261122/ordinary107-post-stop-audit.json`；
终端执行、关闭回收及完整冷启动复验继续待办。再次长时桌面测试前先核对宿主
执行会话生命周期；该中止不能直接解释为旧会话的网络安全风险提示。

第 108 轮仅到登录界面，约 20 秒同样收到父进程 SIGTERM；近期已轮询观察器，
所以“只因久未轮询”不足以解释现象。没有向来宾提交密码或启动命令，新配置目录
不存在。停止后原包、组件、源盘不变，只读 fsck 为 0，仍需日志恢复；审计为
同目录 `ordinary108-post-stop-audit.json`。沙箱内、经批准的普通进程和 PTY 三组
无子进程/无虚拟机的 60 秒控制均正常退出，固定 PTY 输入成功，没有复现中止。
记录为 `exec-lifecycle-controls.json`。目前不继续重复长时桌面运行，也不忽略取消、
修改运行器权限配置或把虚拟机留在执行器之外。

第 109 轮改为一个前台会话同时管理观察器和串行可见输入辅助进程。宿主夹具验证
输入顺序、辅助进程信号掩码，以及真实 SIGTERM 到来后观察器与两个自有子进程的
清理；2 项通过，原有运行器信号回归 5 项通过。普通观察器默认行为保持不变，
只增加可选的非阻塞循环回调。本轮约 794 秒结束，没有提前信号；这一成功对照
不证明之前中止的原因，也不等于安全策略或应用超时改变。

相同 `edb6...` 默认内核和固定服务，经干净第 85 轮源盘、新 `code-data109`、
普通登录/Run/NV 授权显示工作台并完成 Dock 最大化。首次登录引导弹窗经 Escape
关闭；命令面板快捷键未取得预期结果，随后从实际 View 菜单打开 Terminal。
真实提示符下输入并执行 `printf xj380tty109 > t109`，提示符返回；实时读出与停止
磁盘均精确为 11 字节 `xj380tty109`。本地扩展 PID 24 的新报告时间为
`1795372829562`，读回和打开编辑器两项均为 true，工作台实际显示完整报告。

CSD 关闭后窗口和 Dock 项消失，串口明确记录主进程 PID 5、另一个 code 进程
PID 8、crashpad PID 10 等回收。41 个 fork PID 中只有 PID 7 缺少回收记录；
这既不能证明它仍存活，也不能证明全部进程/FD/共享页都已释放，后续需在关机前
读取实际进程状态。大幅相对鼠标移动也未到达预期位置，操作中查看截图后才继续；
不能把旧轮次的关闭尝试全部归为应用死锁。

原生启动器中实际选中“关机”并提交，QEMU 和前台运行器均退出 0，没有强制终止。
停止后 3223 个原版文件、8 个固定组件和源盘哈希不变；只读 fsck 为 0，磁盘 clean
且无需日志恢复。S5 和 EXT4 清理串口标记缺失，运行器原始 `guest_poweroff` 仍为
null；这些字段保留原值，下一轮需用被动 QMP SHUTDOWN 事件补足关机原因证据。
审计为同目录 `ordinary109-post-stop-audit.json`，控制器记录为
`combined-controller-state.json`。原版 shell 环境超时、输入响应、完整回收、重复开关、
冷启动、剪贴板/IME 和 X11 仍未完成总体验收。

第 110 轮从第 109 轮干净停止盘克隆并冷启动，保留 `code-data109`，继续使用相同
内核和 8 个固定组件。工作台恢复项目和集成终端历史，新的终端提示符实际执行
`printf xj380tty110 > t110`，实时与停止磁盘均为精确的 `xj380tty110`；编辑器保存
`hello.txt` 为精确的 `xj380edit110`，停止盘读回一致。新扩展宿主 PID 25、报告时间
`1795374331670` 完成激活、读回和打开编辑器。原生 Run、终端窗口及 Alt+Tab
往返参与了本轮检查，没有替换原版程序文件。

原生终端通过正常文件访问授权读取 `/proc/7/status`：关闭 Code 前是 `Name: code`、
`PPid: 5`、`State: S (sleeping)`、1 个线程；CSD 关闭和主进程 PID 5 退出后，再次
执行相同读取，仍是 sleeping、1 个线程，但 PPid 变为 0。这证明实际进程残留，
已经超出“回收日志缺失”的不确定性。VmSize/Peak 报告为 0，不能据此推断没有映射
或没有资源占用。当前任务列表原生 API 返回 ENOSYS，不能用任务管理器空列表作
回收证据；没有为通过验收而强制杀死残留进程。截图为 `proc7-before110-authorized.png`
和 `proc7-after110-stable.png`，位于本机 `continued-20261123-readiness-events/cold-110/`。

运行器新增可选被动 QMP 审计，只协商 capabilities 和读取事件。碎片消息及四种
关机原因反例、实际无磁盘 QEMU 的宿主 quit 退出 0 反例通过；原有信号测试 5 项和
合并控制器测试 2 项通过。第 110 轮原生选择关机后，QMP 实际记录
`SHUTDOWN {guest: true, reason: guest-shutdown}`，QEMU 与前台运行器均退出 0，
没有强制终止。独立 `guest_poweroff_qmp=0` 保存该证据，原串口字段仍保留 null。

停止后 3223 个原版文件、固定组件及源盘第 109 轮哈希不变；只读 fsck 为 0，磁盘
clean、无需日志恢复。审计为同目录 `cold110-post-stop-audit.json`，QMP 回归状态为
`qmp-audit-state.json`。冷启动的功能步骤已取得证据，但 PID 7 残留、启动/输入迟滞、
PTY 信号/尺寸与扩展重启、完整重复测试和其余协议验收仍未完成。

第 111 轮是独立的暂停诊断，不计入普通桌面验收。原版进程 PID 7 的参数为
`--type=zygote --no-zygote-sandbox --no-sandbox`，在描述符 3 上执行
`ppoll(POLLIN)`。正常 CSD 关闭后，主进程 PID 5 已释放；PID 7 的 seqpacket 对端
已清空、端点 closed、没有排队记录，但用户 pollfd 的 revents 只有 `POLLHUP`。
另一个 zygote PID 8 在该快照时也仍存在，端点同样 closed。Chromium 的
[zygote 循环](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/content/zygote/zygote_linux.cc)
检查 `POLLIN` 后才接收浏览器 EOF 并退出；此前只返回 HUP 会使它继续循环。
没有用强制杀进程掩盖残留。两份快照为本机 `orphan-111/preclose111.json` 和
`postclose111.json`；诊断结束正常关机，QMP guest-shutdown、QEMU 0、只读 fsck 0。

Unix stream/seqpacket 对端关闭现在同时报告请求的 `POLLIN` 和无条件 `POLLHUP`，
缓冲数据读完后仍可读到 EOF。仅修改这一提供者的返回掩码，保留端点引用、锁顺序
和通知协议。最初检查的未知 prctl 返回成功行为没有在此次修复中改动。
实际提供者宿主回归在修改前于 EOF 可读断言失败，修改后 ASan/UBSan 与显式端点
分配账本通过，覆盖两种套接字、空/有缓冲关闭、读取排空及无输入兴趣的 HUP。
相关 Unix 消息、图形地址/凭据和 epoll 宿主测试通过；LSan 不可用且未计入。
图形凭据夹具在默认沙箱读取自己的 SO_PEERCRED 失败，经批准的宿主环境通过。

默认完整构建通过，固定 EOF 修复内核 SHA-256 为
`05761f13ac7c4a2c3c38f36f494144f287c028495fc17ae150a9330aca08f5d7`。
同一 Linux ELF 在宿主 Linux 与四核 KVM 通过通知等待/EOF 的 9 项，另有 Unix IPC
25 项通过，两个来宾均正常关机。证据在
`out/vscode/diagnostics/continued-desktop-20261122/socket-eof/`，实际 KVM 结果在
本机 `continued-20261123-socket-eof/{poll9-kvm4,ipc25-kvm4}/`。
第 112 轮从第 110 轮干净停止盘以原有配置复测，未暂停调试。实际工作台、Dock
最大化及新扩展宿主 PID 25 可见，新报告时间为 `1795376717918`，读回和打开编辑器
均成功。自动打开扩展报告改变了编辑焦点，测试文字误入报告缓冲区；保存冲突
阻止覆盖，实时读取的报告仍是完整 JSON，hello 仍为第 110 轮字节。此后 Explorer
点击、标签关闭、Ctrl+W、Escape 和一次实际 CSD 关闭未取得预期结果；没有提交
新的终端命令。原生 Run 和 Alt+Tab 仍工作。本轮保存、终端及退出回收未通过。

不暂停的快照显示 Code 主进程和扩展仍存活；一个 Code 原生窗口位于 `(0,24)`、
尺寸 `1280x657`，另有原生 Run 窗口。一次 Wayland 通道采样的输出队列为空，两端
Unix stream 字节已读完；这不证明应用处理了输入，更不能确定故障原因。主线程
保存的等待帧是 `ppoll` 的描述符 12/14/34，也不能单独认定死锁或对话框故障。
保留全部失败记录，不将此轮磁盘作为后续配置基线。

实际原生启动器选择关机，QMP 记录 guest-shutdown、QEMU/前台运行器退出 0，
约 1096 秒早于 1500 秒期限，没有强制终止；只读 fsck 为 0。停止盘 3223 个原版
文件、8 个固定组件及第 110 轮源盘哈希一致，磁盘 clean、无需日志恢复。hello 仍
是 `xj380edit110`，t112 不存在，新扩展报告仍完整；审计为
`out/vscode/diagnostics/continued-desktop-20261122/desktop112-post-stop-audit.json`。
第 113 轮从原第 110 轮源盘验证未编辑缓冲区时的关闭回收，结果见下文；本次保存
冲突后的输入故障继续独立定位，不能用关闭对照或 ABI 回归替代完整功能验收。

第 113 轮使用相同 EOF 修复内核、固定组件及原第 110 轮源盘；普通登录、Run、NV
授权和 Dock 最大化后显示原版工作台，hello 为 `xj380edit110`。没有提交文档编辑
或新的终端命令，关闭前未读到新扩展报告，不作扩展激活或完整功能通过声明。
一次实际 CSD 点击后窗口和 Dock 项消失，最终释放日志包含主进程 PID 5、两个
zygote PID 7/8、crashpad PID 10。两次不暂停的完整进程快照确认 PID 5/7/8 消失，
这为修正 EOF 可读掩码提供了实际程序关闭证据。

完整进程族回收仍失败：47 个 fork PID 中 22 个未收集。`copilot-runtime` PID 26
成为 PPid 0 的存活进程，其下 21 个子进程为 ZOMBIE、PPid 26、FD 清理状态为 2。
主线程保存的等待是无期限私有 futex；线程 174/175/177/178 保存的栈位于
`clone3 -> process_fork -> ipc_recv_wait2`，一个已退出子进程保留 exit_group 127
帧。当前 vfork 等待按消息类型取出通知，发现 PID 不符后转发给上一级进程；
并发等待可能因此丢失所属通知，wait4 也可能消费 EPID。该线索尚需独立并发回归
和生命周期修复，不能用强制结束残留或取消应用功能代替。

物理页粗计数从启动前空闲 `5893009408` 字节，到加载后 `1522434048` 字节，再到
关闭后 `5580894208` 字节；三次内核堆映射均为 256 MiB。缓存、常驻 Wayland 服务
和 Copilot 残留尚未逐项归属，这些总量不是泄漏证明或零泄漏验收。
原生启动器正常关机，QMP guest-shutdown、QEMU/前台运行器退出 0，约 895 秒早于
1200 秒期限；只读 fsck 为 0。停止盘 3223 个原版文件、8 个固定组件与源盘哈希
一致，磁盘 clean、无需日志恢复；hello 未变，扩展报告仍为旧记录。审计为
`out/vscode/diagnostics/continued-desktop-20261122/close113-post-stop-audit.json`。
本次代码与回归修改的独立补丁为同目录 `socket-eof/changes.patch`。所有自有来宾、
观察器及审计均已退出，完整回收、输入故障和其余验收条件继续作为未完成项保留。
过程证据在本机 `continued-20261123-socket-eof/close-113/`。

2026-11-22 接续检查：管道用户缓冲区适配器已保留后端的负数错误，避免把
`-EINTR` 当作拷贝长度后改报 `EFAULT`。旧内核上的同一 Linux ELF 失败，修复后
单核、四核 KVM 各通过 4 项；4 GiB 四核下原版 Electron 的 28 个并发子进程通过。
完整构建记录及停止后审计位于 `out/vscode/diagnostics/continued-pipe-20261122/`，
固定内核 SHA-256 为
`312a8287739042c21e995d5297e6abcf95a2ef53964a9bb579051d018a97bd60`。
这些结果尚不能替代实际 VS Code 终端与扩展验收。

第 99 轮确认观察器和 QEMU 已停止。最后截图仍为原生 Run 输入框，新的
`code-data99` 目录没有创建；不得把该轮算作授权或应用启动成功。运行器超时强制
结束来宾，磁盘仍需日志恢复；保留原盘，不将其用作下一轮源盘。停止后原版 code
哈希不变，审计为 `out/vscode/diagnostics/continued-desktop-20261122/ordinary99-audit.json`。
冷启动运行器现在提供 `--new-profile NAME`，在克隆前拒绝源盘中的已有名称，并将
实际配置目录写入启动命令和验收记录；保留默认扩展及普通桌面入口。

第 100/101 轮的 Linux GUI 启动器在原生 Run 预检阶段被拒绝，原生计算器可正常启动。
Run 新增的失败日志确定错误为 `EACCES`，没有创建 Linux GUI 进程。检查冻结内核
发现，以上 `312a...` 产物仍包含另一个工作流随后撤销的 `/apps/system` 权限策略
（引入为 OpenXJ380 `827f6288`，回退为 `f122bd6c`），不能代表当前源码的权限行为。
回退后完整构建通过，新的固定内核为
`5906856284eec2e99a06809cf7d9ead5384ab799fe00d54db9abddc65b821543`，
后续沿用正常原生访问授权复验。详见同目录 `permission-policy-audit.json`。
第 100/101 轮均通过原生启动器结束，QEMU 与只读 fsck 返回 0，磁盘 clean 且无需
日志恢复；第 100 轮缺少 S5 串口标记，第 101 轮 S5 证据齐全。两轮均不属于 VS Code
图形启动通过。运行器的 `--run-dialog` 只替换明确指定的原生 Run 产物，并独立记录
其哈希；本次用于获取失败日志。

第 102 轮使用回退后的 `590685...` 内核，从普通 Run 入口成功创建 Linux GUI
进程，原生访问授权后显示原版 VS Code 工作台。新配置目录为 `code-data102`，
原有扩展目录和账户共享存储仍保留。经真实编辑器保存 `xj380edit102`；实际终端
执行 `printf xj380tty102 > t102`，提示符返回，项目目录文件精确为 `xj380tty102`。
原生 Dock 最大化后工作台和终端完成重新布局。本地扩展命令可见并已调用，但报告
仍是源盘旧记录；单次 CSD 关闭也未证明主进程退出。保留软件绘制及 `--no-sandbox`
试验限制，不能报告日常可用。

该轮原生启动器关机请求未在观察器 1800 秒期限前完成，最终 QEMU 被运行器终止。
停止后只读检查：3223 个原版程序包文件全部符合原始清单，清单与源盘、运行锁一致；
上述编辑、终端文件字节均存在，固定组件和源盘哈希未变。只读 fsck 为 0，但日志
仍需恢复，S5 与 EXT4 清理标记缺失；不复用该脏盘、不回放或修复，也未证明跨启动
持久性。审计为同目录 `ordinary102-post-stop-audit.json`。

同一固定内核的四核独立对照中，原版 Electron Node 模式的定时器、工作线程、fork
IPC 和文件系统 4 项通过并正常退出。初始化约 3297 ms，其中 fork 调用约 2380 ms；
稳态定时器迟到、线程与子进程往返的最大观测值约 25 ms。这不覆盖 Chromium utility
process 的 MessagePort 或扩展宿主协议。桌面运行时的三次各核指令采样大多落在
HPET 读计数器，仍需验证调用方和耗时，不能仅据此认定应更换时钟实现。对照为
`event-loop-current-4-comparison.json`，采样为 `ordinary102-cpu-locations.json`。

后续修复把 fork 的 PCB/TCB、页表与 VMA/懒分配快照、字符串、栈和队列节点准备
移出创建自旋锁。父进程准备票据稳定源地址空间，内存操作互斥保护映射快照；
`mremap` 和显式用户范围映射也进入该互斥。完整子进程通过预分配节点发布，构造票据
保持到 procfs 观察结束；发布失败回收私有资源并恢复 TID 写入，vfork 等待仅保留缓存
PID。保留原有私有页复制、共享页引用及 syscall 入口浮点快照，没有引入 COW。

完整构建及宿主故障注入、内存/线程/退出回归通过。固定内核
`fff3994eb23600716bf82e9cf9d774f03ea178648ebcb3bafb41d1ec23fa68ef`
在 KVM 单核/四核分别通过 fork/clone 浮点 4 项，四核进程身份 8 项、Unix IPC 25 项
及原版 Electron Node 模式 4 项通过，五轮来宾正常关机。新旧各一次对照中，fork
耗时从约 2380 ms 变为 2861 ms；移出临界区不等于同步 fork 更快，不能据此声称
桌面卡顿已修复。证据为同目录 `fork-preparation-state.json` 和
`fork-preparation-qemu-results.json`。

第 103 轮以该内核、相同固定服务和 6 GiB 内存从干净源盘复验普通桌面入口。
普通登录、Run 的 9 个实际参数及原生 NV 授权均有记录；工作台保存
`xj380edit103`，原生 Dock 最大化并重新布局。终端面板已出现，但未观察到 shell
提示符、未提交终端命令。扩展宿主 PID 23 再次超过 60 秒未就绪；其日志稍后才
开始，报告仍与源盘旧记录完全相同。一次重输面板查询清除了 `>` 前缀，已纠正后
再执行正确终端命令；这段操作等待不能全部归于内核延迟。

观察器在记录约 1090 秒时收到 SIGTERM（15），在配置的 1800 秒期限前中断，
清理逻辑随后终止 QEMU（-9）。没有捕获信号发送者，不能据此归因为安全风控。
尚未发送 CSD 关闭或原生启动器关机请求，不能将该轮计为正常退出或关闭失败。
停止后审计确认全部 3223 个原版文件、8 个固定组件和干净源盘哈希未变，编辑文本
精确存在；只读 fsck 为 0，但仍有日志恢复标志，没有 S5/EXT4 清理证据。保留这张
中断盘，不回放、修复或复用。宿主末次记录有约 190 MiB 的 QEMU 内存换出，该轮
也不能作为无换页的性能测量。详见 `ordinary103-post-stop-audit.json`；目标仍未完成。

后续增加默认关闭的 `CONFIG_PROFILE_CLOCK_READS` 诊断。启用时仅在 `nanoTime`
入口对返回地址做有界原子计数，由独立内核线程周期性尝试输出增量；热路径不分配、
不输出日志、不取得阻塞锁。它没有替换 HPET 或改变换算、调度策略。诊断模式将
`nanoTime` 设为不可内联，以区分实际调用位置；数据是调用次数，不能解释为 CPU
耗时或完整调用栈。输出也会带来额外工作，因此启用诊断的桌面结果不能直接替代
默认构建的性能或最终验收。两份公共头保持一致，有并发注册、增量、碰撞和溢出
计数的宿主回归。默认完整构建通过，默认产物没有诊断工作线程符号。

固定诊断内核 `75b19dd9d45262b74d772e175455a19c7da8e878b778515cf7716a5ffa3333ce`
在四核 KVM 上通过原版 Electron Node 模式 4 项，并正常关机；测试结束前没有完整
计数区间，不能据其输出估计调用分布。第 104 轮使用该内核和相同固定服务，仅完成
登录与打开 Run，尚未输入 Code 命令时，观察器约 146 秒收到 SIGTERM，早于 900 秒
期限；来源仍未知，末次 QEMU 未换出内存，未记录内存保护或安全拒绝。停止后 3223
个原版文件和 8 个组件均匹配，新配置目录不存在，源盘未变。只读 fsck 为 0，但仍需
日志恢复；保留中断盘，不回放、修复或复用。桌面空闲阶段的三个完整约 30 秒区间
无丢弃计数，约 53% 调用来自 `timer_handle`、17% 来自 `scheduler_sleep_ns`；这不是
Code 负载下的证据，也不证明这些函数消耗了相同比例的 CPU。详见同目录
`clock-profile/state.json`、`clock-profile/idle104-counts.json` 与
`ordinary104-post-stop-audit.json`。

第 105 轮使用同一诊断内核，从普通 Run、新配置目录及原生授权进入工作台，
原生 Dock 最大化与重新排版可见。原版日志记录 Agent Host 的 MessagePort 已取得并
建立协议连接；这只覆盖该通道，不能替代本地扩展激活。扩展报告仍是源盘旧内容，
没有终端、编辑或关闭操作的通过证据。观察器约 402 秒再次收到 SIGTERM，新增记录
确认发送者为其 Codex 父进程（相同 PID 116187，UID 1000，短名称 `codex`），但没有
发送原因。不能据此归因为平台安全拒绝或账户封禁，也不能追溯前几轮的未知来源。
清理后 QEMU 与观察器均已退出；CSD 助手在身份检查时发现 QEMU 已消失，未发送
关闭输入。停止后原包 3223 个文件、8 个固定组件和源盘不变，只读 fsck 为 0，但
仍需日志恢复；中断盘保留。证据为 `ordinary105-post-stop-audit.json` 与
`risk-review-20261123.json`，终端、扩展及正常退出仍未通过。

第 105 轮还显示诊断的逐行输出会耗尽 32 条串口记录队列，使 Code 负载下的区间
结束标记缺失；不能用这些部分记录计算完整分布。输出现改为将多行装入一个有界
非等待记录，保留逐行丢弃统计；96 个调用点、最大宽度和发布失败的实际输出函数
回归通过。新固定诊断内核
`e40efb66572b3d001f2c70f2dd17f44ff347094387b0534b8deb6da772e72015`
在四核 KVM 下再次通过原版 Electron Node 模式 4 项并正常关机，取得完整首个计数
区间；该区间包含启动与短测试，不能解释为稳态 Node 或 Code 工作台分布。完整
默认构建再次通过，诊断符号未进入默认产物。长时桌面重试暂缓，先核实宿主执行
生命周期；不忽略取消或在执行器外遗留虚拟机。

第 106 轮使用合并输出的诊断内核、新配置目录与同一固定服务，经普通登录、Run、
原生授权显示工作台，并由 Dock 最大化。20 个计数区间完整、无拒绝或丢弃；Code
负载后每约 30 秒记录约 330 万至 350 万次时钟调用，主要来自 `timer_handle`、
`scheduler_sleep_ns`、`sys_epoll_wait` 与 `poll_kernel_fds`。这是调用频率，不能解释为
CPU 时间比例；启用计数本身也会增加工作。它把下一步定位收敛到等待/唤醒路径，
不能据此直接更换 HPET。该轮运行到配置的 600 秒期限，没有提前信号中断；复用
一个前台键鼠会话不构成中断原因的对照证明。CSD 按钮点击未证明退出，原生启动器
已出现，但未在期限前提交关机。一个延迟截图后多余的外部点击也计入操作记录，
不把这段等待全归于内核。观察器按期限终止 QEMU，原包 3223 个文件、8 个组件和
源盘不变，只读 fsck 为 0，仍需日志恢复。保留该盘，不复用为干净源盘。详见
`ordinary106-post-stop-audit.json`、`clock-profile/ordinary106-counts.json`。

新增 `tests/linux_vscode_shell_env.js` 与运行器 `--vscode-shell-env`，使用未修改的
Code ELF 复现直接启动、分离会话、登录交互 shell、原版环境提取命令及管道 EOF。
只传入合成环境，不记录环境内容，保留原版 10 秒期限。独立四核、2 GiB 来宾的
4 项通过，完整命令约 2.07 秒；父进程持有额外 512 MiB 已写入数据时，创建子进程
返回 ENOMEM，该失败来宾仍正常关机。同一最终脚本的两轮 4 GiB 对照均通过 4 项，
512 MiB/无额外数据时完整命令分别约 2.07/1.97 秒，直接启动分别约 4.51/3.49 秒。
每种配置只测一次，不能把容量失败当作耗时回归，也没有在隔离环境复现桌面中的
shell 超时。`--vscode-shell-dirty-mib` 和 `--memory-mib` 是明确记录的诊断参数，
不改变默认内存、原程序、原版期限或桌面入口要求。结果为
`clock-profile/shell-env-capacity-results.json`；这些 Node 模式结果不替代终端与扩展验收。

## 普通桌面入口

`user/linux_gui/` 是普通功能应用，安装到
`/apps/system/linux-gui/linux-gui.elf`。它没有加入可信系统组件白名单。无参数时
使用已有文件选择器；有参数时保留应用的实际参数，不按程序名注入选项。
原生访问授权完成后，才读取最终 Linux UID、创建所有者专用的运行目录并连接
显示服务；不存在服务时，以同一批准后的身份启动原生 Wayland 服务。连接须通过
SO_PEERCRED 所有者校验，不复用其他 UID 的服务，也不在失败时终止共享服务。
应用通过原样 `execve` 保留该身份和访问掩码。

显示套接字使用 `/tmp/xj380-runtime-UID/wayland-0`，目录为 0700；输出日志保存在
用户目录的 `.xj380-linux-gui/application-PID.log`，目录为 0700、文件为 0600，
拒绝符号链接及所有者/权限不符的已有目录。日志不写入 `/config`；启动器不主动
转储应用的环境变量或凭据。文件选择器、拒绝授权、错误窗口仍需独立来宾验收。

2026-11-25 的离线四核来宾复测保留生产登录与桌面。运行框只输入 `/apps/vscode/code`、
双击桌面快捷方式、在文件管理器双击原始 `code`，三种操作均在测试账户批准文件访问后
进入原版 Linux ELF。三次均未显示工作台：各自应用日志在 Chromium
`sandbox/linux/services/credentials.cc:131` 记录 `ENOSYS` 后退出。替换测试登录的
裸 `execve` 探针此前在文件读取时返回 `EACCES`，没有经过这套桌面授权流程。

独立诊断内核跟踪到致命错误前最后一次 `ENOSYS` 来自 `clone`（56）。此前的
`setpriority`（141）也返回 `ENOSYS`，但进程继续运行到 `clone`。另一次离线四核
复测经同一运行框和正常授权启动，记录到标志 `0x10000011`，即
`CLONE_NEWUSER | SIGCHLD`。应用日志确认 Chromium 在同一位置中止。临时跟踪已
移除。复测停机后从 ext4 读取的 `code` SHA-256 与原包一致。两次复测证据分别在
`out/vscode/diagnostics/noarg-authorized-20261125/` 和
`out/vscode/diagnostics/noarg-clone-flags-20261125/`。

`/proc/PID/status` 和 `/proc/PID/task/TID/status` 现在报告 `NoNewPrivs`、`Seccomp`
和 `Seccomp_filters`。独立四核离线来宾验证了读取值从 `0/0/0` 变为 `1/2/1`，
并验证过滤器拒绝指定 syscall。能力集回归使用同一测试 ELF 在宿主和来宾分别
通过 16 项。证据分别见 `out/vscode/diagnostics/seccomp-final-20261125/` 和
`out/vscode/diagnostics/capabilities-final-20261125/`。这两组测试均未启动 VS Code。

用户命名空间的 UID/GID 映射基础已接入 Linux 身份查询和 ELF auxv。初始命名空间
使用恒等映射，原生授权和磁盘属主仍使用现有身份。映射内部可以明确区分未映射 ID
与用户态显示值 `65534`。`CLONE_NEWUSER` 仍返回 `ENOSYS`。后续需要独立的 Linux
凭据、映射写入授权和进程隔离，再验收工作台和真实渲染进程的沙箱。

Linux 身份查询、ELF auxv 和 Linux 进程的 `/proc/PID/status`、`/proc/PID/task/TID/status`
使用同一套权限锁保护的 UID/GID 快照，避免角色变化时两个值来自不同状态。设置了 `no_new_privs`
或安装了 seccomp 的线程不能经原生启动、文件选择器或回调注册创建不继承约束的工作。
宿主测试覆盖正常启动、受限调用的拒绝和线程创建失败时释放过滤器引用。四核离线来宾
通过普通原生协调器启动 Linux 探针，确认过滤器安装前 `fork`、`clone` 子进程不受限制，
安装后两者均继承并实际执行过滤器；见 `out/vscode/diagnostics/seccomp-inheritance-final-20261126/`。
同一来宾探针也验证 `prctl(PR_SET_SECCOMP)` 和 `seccomp(SECCOMP_SET_MODE_FILTER)` 的
错误优先级，以及失败后过滤状态保持为零。四核离线结果见
`out/vscode/diagnostics/seccomp-errno-verified-20261126-wvcyl_1n/result.json`。
同一内核经生产登录和运行框复测，原版 `code` 执行后仍在 Chromium 沙箱凭据初始化时报
`ENOSYS` 并退出。关机后读取的应用 SHA-256 与启动前相同。见
`out/vscode/diagnostics/noarg-current-complete-20261126-kabfe4l6/result.json`。
本次未显示工作台，也未验证 Chromium 渲染进程的隔离。

真实登录完成资料目录初始化后，内核才发布本次启动期间唯一的会话身份。桌面、Dock 和
Win+R 由内核为已认证会话启动；文件管理器及 Linux 图形启动器沿实际父进程继承身份。
普通启动与就绪标志不能为无身份的进程授予当前会话的身份。即使同名账户重新登录，旧进程
及其子进程也只能保留旧身份。角色变化和 `execve` 不改变该身份；目前它不参与磁盘访问
授权，也未启用用户命名空间。后续凭据及命名空间对象必须独立于原生角色，待映射写入、
能力收缩及 PID、网络和文件系统边界可验证后，再为原版 Chromium 开放实际使用的入口。
会话身份只用来区分所有者；映射写入仍要校验具体命名空间、写入者凭据和允许的 ID 范围。
最终验收需分别从文件管理器双击和运行框启动原版应用，检查应用目录完整性，并验证实际
渲染进程的隔离边界和生效的 seccomp 过滤器。

加入会话身份后，完整 Ninja 构建与 22 项相关宿主测试通过。四核离线来宾重新走普通登录、
Win+R 和文件访问授权，只输入 `/apps/vscode/code`。原版 ELF 执行后仍在同一处沙箱
初始化报 `ENOSYS`，未显示工作台；其 SHA-256 与运行前相同，基础镜像也未改变。
QEMU 退出码为 0，但本轮串口没有 ext4 清理完成标记，不能据此确认文件系统正常收尾。
本轮只走运行框。证据见 `out/vscode/diagnostics/noarg-current-complete-20261126-_230cgv_/result.json`。

Linux 线程现在可以持有内核内部的不可变凭据。一份凭据分别保存实际、有效、保存和
文件系统 UID/GID。fork、vfork 和线程 clone 在发布前取得引用；exec 保留当前线程的
引用，并释放退出线程的引用。没有显式凭据的线程继续读取原生角色投影。身份查询、ELF 启动时的
auxv 和 Linux 进程的 `/proc` 状态使用同一套初始命名空间 ID 转换；原生文件权限与磁盘
属主保持原样。没有系统调用可以安装显式凭据，`CLONE_NEWUSER` 仍返回 `ENOSYS`。

完整 Ninja 构建及 30 项宿主回归通过。四核离线来宾用同一个 Linux ELF 分别验证
Visitor 和诊断 Admin 的初始启动、fork、clone 和 exec。两者的身份查询均与 auxv 一致；
Visitor 读取 `/proc` 得到预期的 `EACCES`，Admin 可读取进程和线程状态并核对其中的
四组 UID/GID。QEMU 退出码为 0，停机后 ext4 的独立只读检查也通过；串口未记录完整的
关机收尾标记。来宾测试未启动 VS Code。结果见
`out/vscode/diagnostics/credentials-guest-20261126-GNcwf2/run/result.json`。

内核内部已实现用户命名空间对象及映射打开描述。每个描述固定目标命名空间和打开者凭据，
写入时另外校验实际调用者。在这个受限模式中，只有同一已认证会话的目标命名空间成员
能提交本人的单条恒等映射；UID/GID 各自仅可发布一次，GID 提交前必须禁用 `setgroups`。
未映射的 ID 投影为 65534；子命名空间保留父对象并继承组禁用状态。新建原生任务的入口
也会拒绝已有 Linux 用户命名空间的调用者，防止创建不继承命名空间的工作。

procfs 现已接入这三个映射写入口。创建 PID 目录时，只有已持有非初始用户命名空间的
Linux 进程才有 `uid_map`、`gid_map` 和 `setgroups` 节点。普通 `open/openat` 从
解析后的节点取得进程上下文，在 FD 发布前固定命名空间和打开者；进程退出后，旧节点
不能因 PID 重用而重新定位。复制或继承 FD 会共享原来的打开描述。普通 `write` 检查
实际写入线程的权限和偏移，先完整复制少于一页的输入，再尝试发布。procfs 在 VFS 层
仍为只读；向量写、定位写、文件复制和截断不能修改映射。

用户态仍不能创建用户命名空间，初始命名空间也不显示这些接口。内核内部新建的非初始
凭据只在所属命名空间保留处理 ID 映射所需的有效和许可能力。Linux `capget/capset`
识别这些凭据，只接受调用线程自身的选择器；清除许可位后，同一凭据不能再恢复它。
旧的映射 FD 仍要检查当前写入线程的有效能力。能力更新只替换调用线程的凭据，其他线程
保留各自的快照。公开命名空间入口前还要验证 PID、网络和文件系统隔离。原版 Chromium
的自检会在写入映射、清空能力后再创建一层用户命名空间，单次映射成功不能视为沙箱可用。

完整 Ninja 构建通过。宿主回归覆盖旧节点和 PID 重用、复制 FD 共用打开描述、坏指针不发布、
追加写拒绝及通用 procfs 只读规则。四核离线来宾中，两种诊断身份的 `CLONE_NEWUSER` 均
返回 `ENOSYS`；诊断 Admin 能读 `/proc/self/status`，而三个映射节点的存在检查和写打开
均返回 `ENOENT`。QEMU 退出码和停机后的 ext4 只读检查均为 0。结果见
`out/vscode/diagnostics/id-map-guest-20261126-xc_smf92/run/result.json`。这一轮未启动
VS Code，也未测试实际渲染进程的隔离。

独立进程的 Linux `clone` 已支持 `CLONE_SETTLS`。新线程的 FS 基址在发布前保存；
显式零基址也生效，普通 `fork` 仍继承调用者的 TLS。完整 Ninja 构建和 6 项宿主回归通过；
同一个 Linux ELF 在宿主和四核离线来宾各通过 6 个用例，包括 Chromium 使用的
`CLONE_VM | CLONE_VFORK | CLONE_FS | CLONE_SETTLS` 组合下的 TLS 行为与父进程状态。
来宾正常退出后，ext4 只读检查返回 0。证据见
`out/vscode/diagnostics/clone-tls-guest-20261126-UFnATPRx/run/`。这些测试只验证了 TLS，
未启动 VS Code。

后续单独验证了 `CLONE_FS` 的目录和 `umask`。共享上下文随子进程和线程保留，普通
`fork` 取得副本；Linux `getcwd` 的成功返回长度包含结尾 NUL，缓冲区不足时返回
`ERANGE`。同一个 ELF 在宿主和四核离线来宾各通过 5 项，包括 Chromium 所用的
vfork 标志组合、子进程退出后父进程仍能使用共享状态，以及实际文件创建权限。
来宾正常关机后 ext4 只读检查返回 0，见
`out/vscode/diagnostics/clone-fs-guest-20261126-efA3gAEL/run/result.json`。

`/proc/self/fdinfo` 保持只读，只允许进程查看自己的描述符；输出 `pos`、`flags` 和
`ino`。节点的 `st_size` 为 0，EOF 由读取回调决定；普通读取推进偏移，`pread` 不推进
偏移。旧内核在首次读取时错误返回 0。描述符关闭后，目录枚举按实际打开的描述符
过滤，不受尚有引用的缓存节点影响。13 项 procfs 宿主回归通过；独立 ELF 在宿主和四核
离线来宾通过目录枚举、分段及定位读取、关闭后三项测试。QEMU 正常关机，ext4 只读检查
返回 0，见 `out/vscode/diagnostics/proc-fdinfo-final-20261126-XBBrjUll/run/result.json`。
本轮只运行兼容性探针，未启动 VS Code。

内核已有基于已持有 vnode 的限根路径查找。绝对路径从指定根开始，`..` 在根处停止，
相对起点必须在根内。文本符号链接与余下路径逐段解析，绝对目标仍从指定根开始；
系统路径别名、全局链接缓存和 procfs 动态链接不参与这种查找。后端解析名称后，要在
加锁取得子节点时重新核对父目录归属；返回节点前再检查一次。宿主 VFS 回归覆盖了
这些行为、边界错误及查找期间目录移出指定根的情况。启用此内部代码后的完整构建、
四核来宾 `fdinfo` 复测及停机磁盘检查通过，见
`out/vscode/diagnostics/vfs-scoped-lookup-20261126-aJKCh61t/run/result.json`。
该来宾探针没有调用限根接口；限根查找目前只有宿主回归证据。

Linux 初始命名空间中，有效 UID 为 0 的进程现可用 `chroot` 安装受限根。内核在
VFS 目录锁下复核查找时的根和目标的祖先关系，并在同一次更新中将根外 cwd 移到
新根。普通 fork 复制这份状态，`CLONE_FS` 共享；`getcwd` 输出根内路径。
`open/openat`、`stat/newfstatat/statx`、`readlink/readlinkat` 和 `chdir/fchdir`
使用持有的目录节点，根外目录描述符不能充当路径起点。对已经持有的普通描述符，
直接读写及 `fstat` 保留原语义。两套 syscall 分发都拒绝尚未接入的路径操作，
包括按路径创建和删除、exec、挂载、路径套接字、inotify 和原生入口。

锁定版 Chromium 会让短命的 `CLONE_FS` 子进程将自己的只读 `/proc/self/fdinfo/`
作为共享根；之后用之前打开的真实 procfs 描述符检查自己的线程数和已打开的描述符。
对照 [凭据代码](https://github.com/chromium/chromium/blob/150.0.7871.250/sandbox/linux/services/credentials.cc)、
[线程检查](https://github.com/chromium/chromium/blob/150.0.7871.250/sandbox/linux/services/thread_helpers.cc) 和
[描述符检查](https://github.com/chromium/chromium/blob/150.0.7871.250/sandbox/linux/services/proc_util.cc)。
XJ380 单独提供这几个只读操作：从真实 procfs 根描述符检查本进程 `self/task/`，
或打开本进程的 `self/fd/`，并从后者列举和查询已打开描述符的元数据。不能用它
打开目标文件、切换当前目录、枚举 procfs 根或读取其他进程的描述符目录。

四核离线来宾运行独立 ELF，覆盖普通身份被拒绝、真实根切换、根内文件与符号链接、
根外访问拒绝、拦截尚不支持的入口、fork 独立复制及 `CLONE_FS` 共享。procfs 用例
使用 `CLONE_FS | CLONE_VM | CLONE_VFORK | CLONE_SETTLS`，确认辅助子进程退出后
父进程仍在受限根内，且保留的 procfs 描述符只支持本进程元数据。普通 `fdinfo` 来宾
回归也独立复测。两次退出与停机后的 ext4 只读检查均返回 0，结果见
`out/vscode/diagnostics/scoped-root-final-20261126-JjVoGyyk/scoped-root/result.json` 和
`out/vscode/diagnostics/scoped-root-final-20261126-JjVoGyyk/proc-fdinfo/result.json`。

随后将 procfs 的数字路径、`self`、任务枚举和进程状态字段接到读取者的 PID 视图。
内核仍用全局编号管理任务和缓存；已有 procfs 节点及描述符继续检查当前读取者。
Unix 流和顺序包套接字保留连接时或发送时的身份。`SO_PEERCRED`、`SCM_CREDENTIALS`
按接收方的 PID/UID/GID 视图输出；显式发送的凭据用发送方视图校验。宿主回归覆盖
发送方退出、`MSG_PEEK`、同一记录在映射写入前后的读回，以及不可见 PID 和未映射 ID。
宿主系统的 `SO_PEERCRED` 对照调用在该环境返回 `EPERM`。四核离线来宾独立通过全部
25 项 IPC 测试和停机后的 ext4 只读检查，见
`out/vscode/diagnostics/pid-init-ipc-20261126-onI7R38L/guest-ipc/result.json`。

PID 1 开始退出时关闭本空间及后代空间的任务发布。退出清理沿用内核操作取消与
描述符回收流程，等可见后代从进程表撤下后，外部父进程才能收取 PID 1 的退出状态。
活着的本空间 PID 1 接管普通孤儿和已退出的孩子，保留可等待的退出状态。
信号层在排队和应用默认处置时保护 PID 1；同空间不能强制发送 `SIGKILL` 或 `SIGSTOP`，
可见且有权限的祖先可以排队。完整的组停止、继续及相应等待事件仍需单独实现和验证。

私有用户命名空间的 `CAP_SYS_CHROOT` 只准许调用线程请求现有受限根操作。它不会改变
VFS 访问权限；清除有效能力后，即使原生身份是管理员也不能走回初始 UID 的判定。
开启公开入口前，还要拒绝新用户命名空间与旧空间共享 `CLONE_FS`，补齐网络隔离并审查
剩余 syscall。宿主夹具验证了这些内部身份、退出和能力规则，公开 `CLONE_NEWUSER` 仍
返回 `ENOSYS`。还要在正常登录下验证两个无参数启动入口、真实渲染进程的隔离与 seccomp，
并核对应用目录未变；兼容性探针不能代替桌面验收。

完整 Ninja 构建和 33 项相关宿主回归通过。四核离线来宾通过初始命名空间的 8 项孤儿接管、
8 项受限根及 8 项进程身份测试；三组均正常退出，ext4 只读检查通过。受限根和进程身份
使用最终内核。构建、宿主回归、来宾串口和磁盘检查见
`out/vscode/diagnostics/pid-init-ipc-20261126-onI7R38L/`。这一轮未启动 VS Code。

内核为私有网络作用域分配本次启动内不复用的编号。普通 fork 继承编号，exec 保留
进程已有的编号。本系统的 Unix 套接字表按编号隔离抽象地址和路径名称；套接字文件
只作为描述符交付。继承或传递已经连接的 Unix 流及顺序包描述符仍可传输数据；
监听器、未连接套接字和数据报描述符不能在另一个作用域建立连接或收发数据。私有作用域不会进入
全局 IPv4、路由 netlink、接口查询、DNS 或网络配置；即使已有全局套接字描述符，
读写、轮询和修改状态也不会访问全局提供者。

内部克隆准备拒绝新用户或网络作用域与旧空间共用地址空间或描述符表，也拒绝新用户
作用域共用 `CLONE_FS`。两个 syscall 分发表均拒绝私有作用域调用原生网络入口。
公开命名空间标志仍返回 `ENOSYS`；来宾目前无法通过普通 syscall 创建私有网络作用域。
下一步要接入受限的用户命名空间创建和凭据安装，在普通登录身份下验证映射与 PID、
网络隔离，再验证原版程序的两个桌面入口和实际 renderer 的 seccomp。

完整 Ninja 构建与 21 项宿主回归通过，宿主夹具验证了作用域分配和继承、同名 Unix
地址隔离、跨作用域连接传输及对已有全局套接字的拒绝。宿主的 LeakSanitizer 不可用；
保留 AddressSanitizer、UndefinedBehaviorSanitizer 及测试自身的对象回收断言。
四核无网卡来宾通过 25 项初始命名空间 IPC 测试。最终内核又通过 6 项套接字测试，
其中包括通过系统调用查询 `lo` 的名称和索引；宿主的 IPv4 创建返回 `EPERM`，因此
没有这组测试的宿主 Linux 对照。两次来宾均正常关机，停机后 ext4 只读检查通过。
记录见 `out/vscode/diagnostics/net-scope-20261126-nyBiQvdT/`。本轮未启动 VS Code。

第 60 轮 `native-20261121-60-ordinary-desktop/` 保留生产 login、desktop、Dock 和
运行框，普通登录本地测试账户后，经可见的原生文件访问授权启动原版 VS Code。
主进程、子进程和显示服务的批准后身份均为同一账户、UID 50131。该轮创建了原生
CSD 窗口，但内容为黑色，没有可见工作台。日志先记录渲染子进程在
`credentials.cc:365` 因 EPERM 中止，再报告 `renderer launch-failed, code 1002`。
最终通过系统启动器的“关机”正常结束，guest 返回 0，只读 fsck 返回 0；
独立核对关机磁盘的 code ELF 仍为原始 SHA-256
`c9b5e01f7a13f7fcf11b378a8918856ba3e9aa27fc75d0cb85be695fdfa1c925`。
这是普通桌面启动失败证据，不能用已有诊断会话的成功替代。

当前 capget 为非特权身份报告空能力集，而旧 capset 会拒绝其所有调用。
独立 `tests/linux_capabilities.c` 在宿主 Linux 通过；相同 ELF
`3057865c6f642fd66895adbf7c99d1be238244db59bbeccc638740d786810604`
在第 60 轮冻结内核的四核来宾中，明确在清空已有空集合时失败。现在只允许调用
线程对自身的空能力集作幂等清空，仍拒绝任何非零能力和其他线程目标，并校验
版本、实际数组长度及用户指针。16 项在宿主、修复后单核和四核通过，两轮来宾
正常关机；生产处理函数 ASan/UBSan 回归通过。证据为
`out/vscode/diagnostics/capabilities-20261121/`，修复内核 SHA-256
`4316f3a2c7196b4fadaaf2ac8224afbb53204711cc29b8bba6a93178a95448d6`。
此次没有实现完整 Linux capabilities；既有 root 能力集状态与降权语义仍不完整，
不能据此宣称 Electron 沙箱可用。

第 61 轮 `native-20261121-61-ordinary-capabilities/` 在第 60 轮的预启动根目录副本
中仅替换上述修复内核与日志版启动器，保留相同 graphics、Wayland、login、desktop
和 elfrun。它是新的普通桌面会话，不是同盘冷启动。实际显示了原版工作台，打开
`hello.txt` 后经真实选区输入 `xj380ordinary61` 并保存；最终停止磁盘精确为 15 字节，
SHA-256 `979044d7e5a73e511f911006301ee070b1ed85a5f3208f30a6e55e2f23d0272a`。
原版 code ELF 哈希仍不变，只读 fsck 返回 0；私有应用日志也成功保留。

该轮单套 CSD 标题栏和实际拖动通过，移动后原生几何为 `(-56,26,1280,768)`。
终端经原有本地目录信任流程显示 `sh-5.3$`，但没有回显测试命令、没有生成终端
输出文件，不能计为 PTY 读写通过。拖动后的编辑器快捷键、最大化和客户端关闭
也未确认生效。短时输入追踪显示正确按下/释放及修饰键被服务接受，尚不能证明
客户端消费；追踪标志已恢复。需检查原生拖动抓取结束与按钮释放，不提前认定根因。
本地扩展报告没有生成，扩展宿主仍待验收。

针对拖动后的释放路径，`user/wayland/main.cpp` 不再在接受客户端 move/resize 时
清空原按下目标。抓取期间仍抑制普通指针移动，但唯一一次真实按钮释放需要发送给
原目标，即使原生查询暂时仍报告 MOVING。生产函数的 ASan/UBSan 回归已复现旧实现
丢失目标，验证移动、缩放与内容外释放；核心和真实 libwayland 客户端回归、完整
构建通过。证据在 `out/vscode/diagnostics/native-grab-release-20261121/`。
这不等于完整的跨表面隐式 grab，也尚未证明修复了原版应用拖动后的全部输入。

第 62 轮 `native-20261122-62-cold-grab-release-retry/` 复制第 61 轮已停止并检查通过的
磁盘，仅替换上述 Wayland 服务，保留原用户配置和 15 字节文件。普通登录并授权
启动后，约 19 分钟的实际画面仍是启动背景，没有本轮 renderer 日志；没有执行
拖动，因此它不是拖动释放修复的来宾交互通过证据。原生 Dock 的关闭操作随后使
浏览器 PID 5 回收。系统启动器发起关机后 QEMU 退出码为 0，只读 fsck 为 0；预期
S5 串口标记缺失，保留 `guest_poweroff=null`。停止磁盘中的原版 code 哈希及文件
字节均未变化，冷启动验收仍未通过。

下一轮的可选 `tests/linux_gui_debug_launcher.cpp` 仅在测试镜像安装，通过 fork/exec
给原版程序保留 FD 3/4 的私有 DevTools 管道及普通会话环境，不替换生产登录、不开放
网络调试端口。宿主回归检查跨 exec 的 FD 所有权、环境传递和有界分帧。此模式明确
记录 `ordinary_vscode_entry=false`、`diagnostic_private_pipe=true`，不能替代普通入口验收。

第 63 轮 `native-20261122-63-ordinary-debug/` 已收到浏览器版本、真实工作台 URL 和
目标附着回复，`waitingForDebugger=false`；最终只有查询 1–4 的回复，没有渲染侧
Runtime、资源树和页面状态回复。画面仍为空白。冻结内核只读采样覆盖浏览器与
渲染器当前全部 7,316 个共享 memfile 页，发现 2,768 个跨进程物理页别名，别名的
文件页偏移一致；其中两端相同的一块约 10 MiB 区域头部为 TrueType 字体。这不证明
完整 IPC 语义或每个 CPU 的实际缓存视图正确。采样时 CPU 均为空闲路径，检查过的
Unix 队列没有未读字节。原生 Dock 关闭后，助手记录原版子进程
`child=7, waited=7, wait_status=0`。

该轮宿主运行器又以 143 结束，原因未确定；确认 QEMU 已消失后恢复停止磁盘，
只读 fsck 为 0，原版程序哈希及 15 字节文件仍不变。保留 `INTERRUPTED_RUNNER`、
`qemu_exit_status=null` 和 `guest_poweroff=null`。一次后续跟踪命令在原生授权前发现
逗号输入遗漏，已拒绝授权，没有执行原版程序；输入映射随后在真实来宾中验证修正。
这些记录与下一轮真正执行的跟踪分开，不以预定命令当作已导出的事件证据。

第 64 轮 `native-20261122-64-ordinary-trace/` 不通过私有管道助手启动应用，保留
普通登录与功能启动器，启用原版 Chromium 的 `ipc,navigation,toplevel` 跟踪。运行框
一次 40 ms Ctrl+A 没有产生选区，原有路径前缀仍在；已通过冻结图形模块的只读文本
核对发现截断，延长真实按键保持时间并确认完整选区后重输。最终 253 字节命令与请求
逐字相同，实际 argv 也记录了正确的逗号和 JSON 参数，之后才批准原生授权。

原生 Dock 关闭后导出的 `chrome.pftrace` 实为有效 JSON，精确为 6,113,582 字节、
22,585 条事件，与停止磁盘导出的文件相同。画面仍为空白。浏览器记录了
`NavigationURLLoaderImpl::OnReceiveResponse` 和耗时 548 微秒的 `ParseHeaders`，
没有后续可见的 `NotifyResponseStarted` 或 `SendCommitNavigation`。第 46 轮已有
成功导航的跟踪中，这些后续事件存在；其前方有 NetworkService 的哈希
`2820498756` 接收与回复，本轮两个网络服务进程的导出事件中没有这一对。
当时尚未独立确认该哈希的方法名。后续核对已将其确定为
`network::mojom::NetworkService::ParseHeaders`，SHA-256 名称哈希前八位为
`a81d6544`；成功跟踪记录的原版 ELF 相对地址 `0x35dfa70` 也确实返回这个常数。
独立证据为该轮目录的 `parseheaders-rpc-identity.json`，保留早期比较记录不变。
事件缺失仍不能单独证明内核丢失了消息。
`s/f` 流关联跨越的时间不是 `ParseHeaders` 函数耗时。

对照相同 Chromium 版本的
[导航加载器](https://raw.githubusercontent.com/chromium/chromium/150.0.7871.250/content/browser/loader/navigation_url_loader_impl.cc)
与 [NetworkService](https://raw.githubusercontent.com/chromium/chromium/150.0.7871.250/services/network/network_service.cc)，
下一步检查响应头解析回调、网络服务生命周期与 RPC 分发；这是排查方向，尚未确认
根因。没有导入其实现。该轮运行器仍以 143 结束，QEMU 已消失，独立恢复后的只读
fsck 为 0，原版程序哈希和 15 字节文件均未变化；关机返回值保留未知，不计通过。

最终通过系统启动器正常发起关机，日志包含 S5 与 EXT4 清理完成；宿主运行器在
归档前以 143 结束，原因未确定，QEMU 返回值没有被记录。因此结果保留为
`RECOVERED_AFTER_RUNNER_TERMINATED`，`guest_poweroff=null`，不宣称来宾退出码 0
或应用正常关闭。已从停止磁盘补做上述独立核对并归档全部日志及画面。

第 65 轮 `native-20261122-65-network-in-process/` 保持同一冻结内核、软件图形模块和
原版应用，仅通过启动参数启用 `NetworkServiceInProcess2`。只读线程与实际 argv
核对确认浏览器内有 `NetworkService` 线程，没有独立的 Chromium NetworkService
进程；本轮实际显示工作台，并生成本次 PID 23 的本地扩展报告。源磁盘没有该报告。
这支持继续排查进程外网络服务路径，尚未定位兼容层的具体缺陷，该参数仍属诊断配置。

客户端标题栏的一次按下、连续移动和一次物理释放将窗口移至 `(-56,26)`。之后的
键盘输入与 Ctrl+S 确实保存了 `xj380native65`，但停止磁盘证明它写入的是扩展探针
自动打开的 `xj380-extension-result.json`；目标 `hello.txt` 仍为原来的 15 字节。
因此不能把这轮记为目标文件编辑通过，也不能据此断言键盘输入丢失。测试使用过
700 ms 的切换标签快捷键，需在下一轮明确活动文件并用短按排除按键重复影响。
运行器在观察时限结束后以 `-9` 强制终止 QEMU，没有正常应用退出或 S5 证据；
独立只读 fsck 为 0，停止磁盘中的原版 code 长度和 SHA-256 保持不变。完整核对见
该轮 `post-stop-audit.json`，工作台画面、运行时扩展报告与手工输入后的文件分别保存。

第 66 轮 `native-20261122-66-focused-editor/` 用相同冻结产物和进程内网络服务参数
再次冷启动。工作台、本轮扩展报告及原版程序身份均已核验。实际连续拖动把同一原生
窗口移至 `(20,28)`；客户端最大化按钮使其进入 `(0,24)`、`1280×657` 的工作区。
停止磁盘确认 `hello.txt` 为本轮拖动后键盘输入的 `xj380drag66`。后一次输入耗时约
3.04 秒，保存发出后约 2 秒读到目标文件变化。早期画面反馈明显更慢，不能用立即
截图的旧标签推断事件丢失；只读事件环采样确实包含点击按下与释放，没有残留按键。

终端回显了命令，并最终写出 `xj380terminal66\n`，但实际文件名为
`terminal66.txxt`，比请求的 `terminal66.txt` 多一个 `x`。因此不通过精确终端输入
验收，也不能把前面的 ENOENT 回显认定为绝对路径 ABI 缺陷。最小化/恢复的即时
原生快照未证实状态变化，关闭与 ACPI 电源按钮请求也没有给出应用正常退出或 S5
证据。运行器最终强制结束 QEMU，只读 fsck 为 0，完整结果为部分诊断通过。
本轮 QEMU 峰值 RSS 约 6.38 GiB，宿主最低可用内存约 3.38 GiB，未触发内存保护；
这不证明此前 WSL 内存泄漏已经解决。

针对多余字符，私有管道诊断增加了可选的只读 DOM 输入观察器，记录真实事件的
`code`、`repeat`、事件时间和观察时间，最多 256 条，不注入或取消输入。真实
EventTarget 的宿主测试检查重复标志、幂等安装和上限，管道 sanitizer 回归通过。
编译产物和来源哈希位于 `input-trace-20261122/`。冷启动工具显式选择是否组合私有
助手和进程内网络服务模式，并清除源命令中的旧诊断参数；组合命令为 253 字节，
只在该诊断模式省略显式 project 操作数，使用已有配置恢复工作区。宿主回归检查
真实运行框容量和诊断到普通入口的复位，避免把助手或旧跟踪混入普通验收。

第 67 轮 `native-20261122-67-input-observer/` 收到真实工作台的 Runtime 回复及
观察器就绪事件。四次终端命令交替请求串口浮层开/关。停止磁盘中首个 `p67a`
为 `x0x1x2x3xxxx4x5\n`，其余三个文件均为 `x0x1x2x3x4x5\n`。采样区间原生
事件环稳定、未绕回：106 次按下与 106 次释放，其中 `x` 各 24 次；相应 DOM
记录额外出现三次 `repeat=true` 的 `x`。该次 `x` 的 DOM 按下/释放事件间隔为
1,691.5 ms，而注入命令请求保持 40 ms。这证明本次额外字符来自客户端自动重复。
仅首次开启浮层的试验出现重复，再次开启未复现，不能据此断言浮层是原因。

目前没有注入端实际释放时刻，原生事件环也没有时间戳，因此还不能区分 QEMU
注入、内核输入路由和服务派发中的延迟。下一步需要同时记录模拟键盘入队与取出
时刻。私有助手最终记录原版应用 `child=7, waited=7, wait_status=0`，但关机选项
确认没有赶上观察时限，未执行 Enter，QEMU 被运行器强制结束。独立只读 fsck 为 0，
原版程序哈希不变。本轮是诊断证据，不计入普通入口和完整交互验收。

冷启动工具的 `--input-source-trace` 现可独立记录 QEMU 的键值、模拟 PS/2 入队及
设备取数，写入 `qemu-input.trace`；时间戳必须显式开启。32 MiB、无系统盘的独立
宿主冒烟验证已收到实际按下和释放，40 ms 请求对应本次源端间隔约 43.87 ms，
QEMU 正常退出。这仅验证跟踪能力，尚未测量 XJ380 会话的源端时序；记录位于
`input-trace-20261122/source-trace-smoke/timestamped-result.json`。

第 68 轮 `native-20261122-68-source-input/` 已加入源端时间戳。24 次物理 `x`
按下/释放在 QEMU 中实际保持约 39.09–40.02 ms；四个停止磁盘文件均为
`x0x1x2x3x4x5\n`，本轮 226 条 DOM 记录没有 `repeat=true`。最长一次 `x`
的 DOM 事件间隔为 894.4 ms，但观察器收到两事件的间隔只有 3.8 ms，不能将
事件时间差直接当作应用实际保持状态的时长。这轮没有复现第 67 轮的多余字符。

非停机采样在第一条命令 `p68a` 输入期间看到原始输入队列积压最多 12 条，
相应时段服务事件环多次保持已读完。采样只覆盖第一条命令，不能推广至后三条，
也不能排除短暂的在途服务阻塞。它支持继续检查服务之前的输入分发路径，尚未
捕获具体阻塞调用。第 68 轮 QEMU 的后续 `-trace` 参数重置了跟踪目的地，实际
时间戳数据在 `qemu.log`；后续运行器将目的文件参数放到最后，并保留实际路径记录。

停止磁盘独立核对原版 code 的 224,001,272 字节及 SHA-256 不变。助手记录原版
应用退出状态 0，QEMU 返回 0，宿主 strace 记录 Python `exit_group(0)`；外层工具
返回 143 不代表这些进程被终止。原生关机选项已确认执行，但没有预期 S5 日志，
故 `guest_poweroff` 仍保留 null。只读 fsck 为 0，核对见 `post-stop-audit.json`。

生产分发原先逐事件释放并重新获取窗口生命周期 gate，允许绘制操作插入已排队的
按下和释放之间。新增生产分发/真实队列回归让释放在按下发布时入队，并模拟等待
绘制者；旧实现失败，修复后释放在绘制前到达。现在原有最多 64 条有序批次共享
一次生命周期保护，空队列不取得该保护；权限、焦点、事件顺序与批次上限不变，
服务轮询仍在保护外。输入队列、分发和鼠标的 sanitizer 回归均通过。
私有模块 `input-batch-20261122/graphics-fixed.sys` 仅重编译这一入口对象，其余
72 个链接对象保持原版本；旧对象重编译的差异仅在调试路径信息。固定模块
SHA-256 为 `85f6b4510fbdc2d549f2f7fe96bb97d713d2c2b69c28edfb301748ef48c44ac4`。
正式 `kmods` 构建通过，私有模块与正式构建的可加载代码及数据一致，仅 build-id
不同；72 个复用对象的哈希未变化。

第 69 轮 `native-20261122-69-input-batch/` 使用相同内核和 Wayland 服务显示了
真实工作台，但标题栏 Move 后服务报告 `WAYLAND_NATIVE_INPUT_FAILED` 并移除原生
窗口，原版进程仍在运行。该轮未进行终端输入测试，窗口拖动和整体运行均判失败。
原生关机入口执行后 QEMU 返回 0、只读 fsck 为 0；缺少预期 S5 标记，保留
`guest_poweroff=null`。原版 code 的长度和 SHA-256 由停止磁盘再次核对不变。

已有失败日志没有事件类型。服务现于失败时记录有上限的事件类型、参数、原生状态、
输出队列压力和协议错误；不改变事件处理语义。第 70 轮先验证终端，再复现标题栏
操作，以定位这项真实失败。宿主测试通过不足以把输入批次修改视作已完成的运行时修复。

第 70 轮 `native-20261122-70-input-failure-detail/` 的八次短按到达页面为完整
16 条事件，无重复。第一次队列采样解析器接受了并发 HMP 操作的其他地址读数，
该采样已明确作废；解析器现按请求地址和字宽匹配各行，并验证了混入其他地址与
跨行回复的情形。后续终端采样使用修正后的解析器，323 点中原始队列最多 10 条，
全局消息待发最多 11 条，末尾已排空。

观察运行器提前返回 143，QEMU 消失且最终归档未执行，原因尚未确定。已从停止
磁盘恢复日志：原版 code 身份不变，前三个终端文件均为 `x0x1x2x3x4x5\n`，
第四个存在但为空；不能把第四条或完整终端测试记为通过。停止文件中 182 条 DOM
记录无重复，但日志也可能受中断影响，不推广为所有输入均已处理。独立只读 fsck
为 0，没有正常应用退出或关机证据，标题栏复现尚未进行，结果为 `INTERRUPTED_RUNNER`。
本轮扩展宿主 PID 25 的新报告已产生。第 71 轮使用独立进程会话和明确的 900 秒
观察时限继续定位窗口失败，保留相同内存保护与进程身份校验。

第 71 轮 `native-20261122-71-csd-failure-detail/` 确认失败为左键物理释放：
`event=26 high=272 low=0`，原生状态已为 2，输出队列和附带 FD 数均为 0，
协议错误文本为空。协议核心在接受 xdg Move/Resize 后撤销指针焦点，适配器却保留
旧目标；原生手势结束后的窗口外 Motion 清掉 grab 标志但没有重新进入协议 surface，
随后释放被核心的焦点检查拒绝，适配器因此断开整个客户端。QEMU 经原生关机入口
返回 0，只读 fsck 为 0，原版 code 哈希不变；该轮是明确失败对照。

现在成功开始 Move/Resize 后同时撤销适配器指针目标，物理释放归原生手势处理；
后续窗口内 Motion 才恢复协议指针焦点。真实协议核心和实际适配器的组合回归在
旧代码的同一释放处失败，修复后覆盖移动、缩放、窗口外释放及下一次点击并通过。
原有原生输入与协议回归也通过，完整 `ninja all -j2` 通过。固定服务
`input-batch-20261122/wayland-grab-focus-fixed.elf` SHA-256 为
`9f97adf9fe356aba66ded22d37ed592a52b2993618404d1911226ec866e29570`，43 个复用
链接对象保持不变，没有新增依赖。第 72 轮正在进行真实窗口与后续输入验证，
尚不将组合宿主回归视作应用验收。

第 72 轮 `native-20261122-72-grab-focus-fixed/` 没有再出现输入失败导致客户端断开，
但所有几何快照仍为 `(64,64)`、`1280×768`，不能记为窗口移动通过。部分请求未在
物理释放前确认受理，右侧标题栏点位也可能被完成布局后的工具栏消费；不能只用
这些等待超时推断调度延迟。最后鼠标状态实测 `btn=0`、`left=0`，Move/Resize
锁均为 0。后续 Quick Open 仍有四次 `t` 的客户端自动重复，编辑保存未验证通过，
`hello.txt` 仍为 `xj380ordinary61`。本轮扩展宿主 PID 25 的新报告已产生。

原生关机选项已显示，但确认命令未赶上观察时限，Enter 实际未执行。运行器以 `-9`
结束 QEMU；停止磁盘只读 fsck 返回 4，记录零删除时间的已删除 inode 和位图差异。
保留原始磁盘及错误，不修复或选作下轮干净基线；原版 code 长度及哈希再次核验不变。
本轮结果仅为断连问题的部分回归，完整交互、正常退出和关机均未通过。

随后字节级回归确认另一个独立缺陷：焦点撤销只发出 pointer leave，没有结束该组
的 frame。规范要求包括 enter/leave 在内的逻辑组有结束标记，客户端可积累到
frame 后才处理，见 [Wayland 指针事件规范](https://wayland.freedesktop.org/docs/html/apa.html#protocol-spec-wl_pointer)。
现在只在焦点撤销到空目标时为 v5 指针资源补齐 frame，进入另一个目标时仍合并
原有组，v4 资源不发送不支持的事件。旧字节级断言失败，修复后的协议、真实适配器
组合和独立 libwayland 客户端 sanitizer 回归通过；完整构建通过。固定服务
`input-batch-20261122/wayland-grab-leave-frame.elf` SHA-256 为
`23ea59098518bd14b87c27015249b20e03591802412594bed3b9e57965de95ea`。
第 73 轮用原来的干净基线继续运行验证；该协议修复是否消除实际迟滞尚未证明。

第 73 轮 `native-20261122-73-grab-frame-fixed/` 再次显示完整工作台。单次标题栏
试验通过冻结图形模块的原生 Move 标志观测受理，但在 20 秒内没有看到该标志，
窗口仍为 `(64,64)`、`1280×768`。原生事件环实际收到并读完 14 条焦点、运动和
按钮记录，其中屏幕点 `(700,96)` 对应客户区 `(636,32)`，与窗口原点一致。
页面观察器确认安装，但没有相应 DOM 记录；标题栏事件可能在非客户区处理，
因此不能仅据此断言输入丢失。该轮没有执行 VS Code 内容区键盘或保存测试。

关闭请求也未赶上观察期限，运行器最终强制结束 QEMU；只读 fsck 为 0，原版
code 身份不变，`hello.txt` 仍为原始内容，不记正常应用退出或完整交互通过。
后续先验证内容区编辑/终端，再读取原版客户端报文，区分座席绑定、指针事件组、
非客户区命中与消息分发。可选诊断助手 `wire-input-20261122/wire.elf` 已编译，
仅显式打开原版客户端的 `WAYLAND_DEBUG=client`，没有修改应用文件或权限。
默认助手的重新构建仍与原来字节相同；当时该报文模式仅完成编译，实际执行结果见第 74 轮。

第 74 轮 `native-20261122-74-content-wire/` 从第 62 轮的干净停止磁盘副本启动，
保留普通登录、授权和桌面入口，使用上述冻结 graphics、Wayland 服务与可选私有
观察器、客户端报文日志，并显式请求 `NetworkServiceInProcess2`。普通运行框的
253 字节命令在执行前从实际文本框读回逐字节核对；没有修改原版应用文件。

本轮完成真实内容区操作：扩展宿主 PID 25 新生成报告，确认写入、读回和打开
编辑器；点击 `hello.txt` 后真实键盘输入并保存 `xj380edit74`（11 字节），随后
在真实 `sh-5.3$` 提示符执行命令，`p74` 精确为 `xj380term74\n`（12 字节）。
停止磁盘再次核对上述文件及原版 code 的 224001272 字节长度与 SHA-256，均相符。
客户端新报文明确包含 seat 的键盘、鼠标绑定及输入；将旧应用日志的 14683 字节
前缀排除后，保留本轮 100002 字节报文。页面观察器记录 88 条实际输入，没有
自动重复；其中一次标签点击的页面事件时间戳与观察时间相差约 9.7 秒，仍有迟滞，不能把
本轮无重复等同于输入问题已经完全解决。

终端仍有焦点时发送的 Ctrl+Shift+W 已完整到达页面，但 25 秒内没有应用退出
记录；终端快捷键处理和应用退出路径仍待区分，尚不能认定为内核关闭缺陷。
随后人工核对原生启动器中选中“关机／关闭电源”，实际执行 Enter，QEMU 返回 0、
串口记录 S5 和文件系统清理，停止磁盘只读 fsck 为 0。未生成独立的应用退出
记录，不以系统关机替代正常关闭验收。本轮没有拖动或缩放操作，也没有证明
默认进程拓扑启动；`vscode_acceptance=false`。紧凑归档及逐项核对记录为
`out/vscode/diagnostics/native-20261122-74-content-wire/post-stop-audit.json`。

第 75 轮的默认拓扑对照在启动前检查即失败，没有创建 QEMU 进程。测试准备器
对已有 `/apps/gui-debug` 再次调用 debugfs mkdir，宿主工具返回成功却留下孤立
目录及位图差异。源磁盘与尚未写回准备分区的副本哈希一致，源磁盘没有受到影响；
出错的准备分区原样保留，不修复后冒充干净输入。准备器现在先只读检查目录类型，
只在缺失时创建，已有目录保留后替换助手。真实 GPT/ext4 回归覆盖首次创建、
已有目录、连续替换、文件内容和执行权限，每次替换后的只读 fsck 均为 0；
与启动命令的三项回归合计四项通过。记录为
`out/vscode/diagnostics/native-20261122-75-default-topology-content/`。

第 76 轮 `native-20261122-76-default-topology-content/` 使用修复后的准备器，
从第 74 轮干净磁盘副本保留配置和文件，只移除客户端报文日志及
`NetworkServiceInProcess2` 参数，仍保留私有被动页面观察器。运行框实际命令已
逐字节读回，主进程参数快照也确认没有该参数；独立网络服务最初为 PID 13，
日志记录其退出码 0 后重新启动为 PID 20，后者的实际参数再次确认网络服务角色。
不能仅按启动选项有无猜测进程拓扑。

等待全新扩展报告 450 秒后仍为空白原生窗口。私有页面协议仅完成目标附加，
没有进入页面观察器；磁盘上的扩展报告与源磁盘完全相同，被新的激活时间检查
明确排除，编辑、终端和扩展均不记本轮通过。主进程、渲染器与网络服务的只读
线程及 FD 快照已保存；两类子进程主线程采样包含相同默认消息泵等待位置，
IPC 采样未见这些流端点的数据积压，仍不足以定位根因。后续沿子进程初始化、
消息分发和共享通信状态检查，不把第 74 轮成功当作默认启动已修复。

本轮再次经原生关机入口返回 0，S5 和只读 fsck 为 0，原版 code 哈希不变；
`hello.txt` 与 `p74` 在此冷启动前后保持精确字节。没有独立的应用退出记录。
逐项记录为 `out/vscode/diagnostics/native-20261122-76-default-topology-content/post-stop-audit.json`。
本轮未执行拖动或缩放；后续 CSD 拖动试验应依据实际客户端拖动区域选择点位，
避免把工具栏的非拖动区域当作窗口操作失败。

第 77 轮 `native-20261122-77-headless-bootstrap/` 保留相同冻结内核、软件图形模块、
普通登录和原版 code，使用独立的新 `headless-data` 配置、headless 后端并禁用扩展，
只比较页面启动。新 DevTools 会话确实建立，但 300 秒内仍没有页面查询回复，
没有本轮工作台脚本或扩展激活证据。停止磁盘确认原版 code 哈希不变，新配置目录
存在，先前项目文件字节和扩展报告未变；系统正常关机，QEMU 与只读 fsck 均为 0。
逐项记录为该轮 `post-stop-audit.json`。此模式不预期创建应用窗口，也不算图形验收。

同一原版应用另在宿主 Linux 的隔离副本中以 headless、新配置和禁用扩展启动，
约 2.303 秒取得页面脚本回复，独立网络服务 PID 可见，进程正常退出。请求的项目
文件没有在页面中观察到，不记为编辑通过。宿主与普通来宾的后端、配置和扩展不同，
不能以此推断唯一原因；记录为 `host-headless-20261122/audit.json`。启动准备器现有
五项回归已通过，包括 headless 只允许私有诊断、新配置及与普通入口分离的约束。

第 77 轮共享页采样只读取各共享映射的首尾页，确认 23 组跨进程物理页别名，其中
4 组包含浏览器与网络服务；它不覆盖映射中间页、全部进程或 CPU 的实际读写视图。
最初一次队列解引用错误的采样已单独标无效，不能用其空结果推断没有共享通信。

新增的原创 Linux ABI 用例覆盖 stream socket 端点经 SCM_RIGHTS 在两个进程间
转交、各发送方关闭、PEEK 产生独立 CLOEXEC 描述符、原创建者 SO_PEERCRED、
没有提前 HUP，以及最后接收者关闭后的 EOF。该用例与原有 24 项合并后的同一 ELF
SHA-256 `b10595454bcf0e83d66f089f9e923bc232eb03632ed9b1848cbe8641c4c8b549`
在宿主 Linux 和冻结内核的四核 XJ380 中通过全部 25 项；来宾正常关机。
证据为 `socket-relay-20261122/`。这排除了该探针所覆盖的简单端点转交故障，
仍不能据此宣称 Mojo 或 VS Code 默认启动正确。

第 64 轮第一代网络服务的最后导出事件是一个延迟 15 秒的 ChildThreadImpl 初始化
任务，之后原版日志记录退出码 0；第二代服务收到了 ChildProcessHost::Ping 回复，
第一代没有导出该回复。相同 Chromium 版本源码会在初始化阶段安排 EnsureConnected
检查。下一步在真实网络服务退出前采集栈，区分连接超时与其他退出路径；不能仅凭
计时相近认定已捕获具体退出原因。上述分析未导入上游实现或引入链接依赖。

第 78 轮 `native-20261122-78-network-exit/` 默认拓扑最终显示真实工作台，
浏览器没有请求 `NetworkServiceInProcess2`，快照确认独立网络服务 PID 13。
本轮保留私有页面观察器，并在内核退出入口设置过硬件断点。初版采样按内核 argv
识别子进程，漏掉了保留父进程 exec 参数快照的 fork 子进程；修改后的采样器也未
捕获连接超时栈，工作台出现后已移除。因此没有验证 EnsureConnected 根因。

真实编辑保存后，停止磁盘的 `hello.txt` 精确为 `xj380edit78`；新的扩展宿主 PID 26
报告激活时间 `1795300082462`，读回和打开编辑器均通过。原生 Dock 最大化保留同一
窗口，将几何从 `(64,64,1280,768)` 改为 `(0,24,1280,657)`，客户端实际重新排版，
仍只有一套自绘标题栏。没有执行移动、缩放或最小化/恢复的组合复验。

终端命令超过 30 秒的实时等待后才生成文件，最终精确内容为 `xj380term788\n`，
比请求多一个 `8`。页面 133 条输入记录中有一次 `Digit8 repeat=true`，目标为
TEXTAREA。此次终端输入期间叠加了约 0.6 秒的只读 GDB 暂停，不能据此认定无调试
干扰时的输入结果；终端精确字节验收失败。后续键鼠验收与暂停式采样分别进行。

客户端关闭按钮已点击，22 秒实时等待内没有退出报告；停止磁盘最终有
`child=7, waited=7, wait_status=0`，但未据此单独确认关闭完成先于原生关机操作。
外层运行器返回 143，QEMU 已消失，没有最终退出码或 S5/EXT4 清理完成标记，
保留 `qemu_exit_status=null, guest_poweroff=null`。原分区只读 fsck 返回 0，但明确
跳过 journal 恢复，superblock 仍标记 needs_recovery，不能称为干净关机磁盘。
原镜像保留不动，仅在独立分区副本重放 journal；副本只读 fsck 为 0，核对原版
ELF 哈希不变及上述文件、扩展、退出字节。详细记录为该轮 `post-stop-audit.json`。

第 79 轮从第 74 轮干净源磁盘另建副本，不安装或调用私有助手，不连接 GDB，
专门复验普通入口和物理输入。运行器以独立进程会话启动，持久记录 PID、启动 ticks、
完整命令和日志位置，避免依赖长时间工具会话。共用 GDB 连接器也会在读取该轮的
`debugging-disabled.json` 后拒绝接入，防止暂停式采样干扰按键时序。

这一轮实际运行框命令精确读回为 206 字节，普通授权目标是 `/apps/vscode/code`，
没有页面助手或进程内网络参数。应用启动约九分钟后仍为空白，第一代网络服务
PID 12 退出 0 后重建为 PID 19，没有本轮 renderer 或扩展日志；因此未执行应用内
编辑与终端输入，旧扩展报告也没有计入通过。原生最大化及自绘关闭按钮有响应，
关闭后窗口消失，串口确认主进程 PID 5 已回收。

随后经原生关机入口结束，独立运行器完整保留 QEMU 返回 0、只读 fsck 0。
停止磁盘的 ext4 clean state 有效、needs_recovery 已清除，原版 code 哈希与源磁盘
哈希均不变，项目文件保留原字节。由于没有 S5 串口标记，运行器仍保留
`guest_poweroff=null`，不补写未知的底层电源路径结果。紧凑证据与逐项记录为
`native-20261122-79-ordinary-no-debug/post-stop-audit.json`。普通入口启动尚未验收。

第 80 轮退出栈诊断没有捕获到目标。第一次采样的 VMA 解包长度错误已保留为无效
证据；修正后只取得正常关闭的对照栈。第二次启动停在尚未批准的原生文件权限窗口，
运行器达到期限后强制结束来宾；不能记为第二个原版应用启动失败或正常关机。

第 81、82 轮改用隔离的自动诊断协调器，在 `exit_group` 已经执行、进程尚未拆除
FD/地址空间的断点处，均捕获第一代 NetworkService PID/TID 7 以退出码 0 主动退出。
真实调用者为原版 ELF 相对地址 `0xac32867`，对应包含
`Terminating current process after` 字符串的退出函数；保存的超时参数为 15。
第 81 轮原版日志同时明确记录 `15 seconds with no connection`。因此已经确认连接
超时退出路径，而非仅由耗时猜测。两轮停止后的原版 code 哈希均独立核对不变，
只读 fsck 为 0，guest 正常关机。第 83 轮在采样期限内未观察到该退出，不能记作
再次捕获。三轮均为自动协调器诊断，不是普通桌面入口或完整交互通过。
证据为 `native-20261122-{81,82,83}-automatic-exit/post-stop-audit.json`。

第 82 轮退出前，网络进程的 IPC socket 仍有 2216 字节未读；`Chrome_ChildIOT`
线程处于 WAIT，保存的 Linux 系统调用为 `socket(AF_INET, SOCK_DGRAM, 0)`。
同时发现 netserver 的 socket 创建回调会等待链路/地址就绪，最长 10 秒；诊断来宾
使用 `-nic none`。这是需要进一步用原版应用对照的阻塞线索，不单凭保存的系统调用
帧断言所有空白窗口的唯一原因。

新增原创 `tests/linux_socket_create.c`，同一 Linux ELF SHA-256
`d11d4e03cbdea7b990e92905510632ef36cc0ddfb0a80bd2ab48b08b2bea930c`
在宿主执行，再在无网卡的四核来宾执行。旧来宾模块与本地修改前模块均在首次 UDP
创建时等待约 10 秒后返回 `ENETDOWN`，探针失败且正常关机。修改后的创建路径不再
等待网卡、carrier 或 DHCP；lwIP 尚未初始化时立即返回 `ENETDOWN`，已初始化时
允许没有可用地址/链路的 socket 分配。并未提前启动无网卡 lwIP 或假报网络可用。
初始化发布使用 release/acquire；未修改模块 ABI、GPU 模块或上游 lwIP 实现。

生产创建函数的 ASan/UBSan 回归覆盖未初始化、已初始化但离线、IPv4/IPv6 类型与
协议检查，以及分配失败回收。限定模块构建通过。修改前模块 SHA-256
`ca277ae248f32774950c68d358a08bc5df891cffba2409acd65cf00a723a65eb`
的四核探针失败；修改后
`9725fdecbf2b60aa1457d82907169f56c3adf10276890cad8483fa7753fedf52`
四次调用均小于 0.5 毫秒，探针通过。两轮均确认真实 netserver 成功加载并正常关机，
证据为 `socket-create-20261122/{before-current-4,fixed-current-4}/`。它验证创建延迟，
不代表完整联网功能或 VS Code 验收。

第 84 轮在相同普通桌面源磁盘的独立副本上只替换该网络模块，不安装私有页面
观察器或使用 GDB。经原生登录、Run 全文读回和文件权限确认后，原版程序实际显示
工作台、原文件 `xj380edit74`、shell 提示符以及本轮扩展报告。报告由 PID 27 生成，
激活时间 `1795306591692`，`readbackVerified/editorOpened=true`，与继承的旧报告
不同。独立 stderr 中未见本轮的 `seconds with no connection` 日志，但这不能证明
所有启动故障已经解决。

原生 Dock 将同一 CSD 窗口从 `(96,96), 1280×768` 最大化到
`(0,24), 1280×657`；完成重排后的截图显示自绘标题栏按钮。随后客户区点击、
字符和快捷键未产生预期效果，`hello.txt` 没有变成 `xj380edit84`；终端命令测试
没有执行。单键采样确认服务事件写读计数由 56/56 变为 58/58，但未采集本轮
客户端协议接收日志，因此仍不能把服务消费等同于应用响应。

自绘关闭和原生 Dock 关闭尝试之后未取得应用正常退出，QEMU 的协作 ACPI 请求也
未完成关机；宿主运行器达到 1400 秒期限后强制结束，`forced_qemu_exit=-9`。
原始磁盘需要日志恢复，不能用跳过 journal 的只读 fsck=0 声称干净关机。保留原盘，
仅在独立分区副本重放日志后核对原版 code 哈希、旧文件和新的扩展报告。结果为
`native-20261122-84-ordinary-offline-socket/post-stop-audit.json`，不记交互或退出通过。
下一轮在干净源副本提供普通 Run 快捷方式，显式启用客户端 Wayland 日志，并先在
普通尺寸验证输入，再与最大化比较；继承日志的字节前缀单独记录，不计为新事件。

第 85 轮 `native-20261122-85-client-input/` 从干净停止磁盘启动，保留相同冻结
内核、Wayland、软件图形和修复后的网络模块。普通登录后通过原生 Run 启动原版
程序，启用客户端 Wayland 报文，没有私有页面观察器或 GDB 暂停。实际显示工作台，
新的扩展报告时间为 `1795307837637`，读回与打开编辑器成功；不能用与源盘相同的
扩展 PID 25 单独判断报告是否为本轮生成。

全程保持普通窗口尺寸，未执行最大化。原版客户端的 `wl_keyboard` 日志包含完整
Ctrl+P 按下、释放及修饰键回零；`wl_pointer` 收到 BTN_LEFT 的按下/释放和 frame。
页面没有打开 Quick Open，文件树点击也未切换编辑器，`hello.txt` 保持
`xj380edit74`。这将当前问题缩小到客户端收到协议事件之后，仍不能把协议接收
等同于 Chromium 分发或页面响应通过。最小化/恢复保留同一个原生窗口、恢复原坐标
和焦点，客户端收到 leave/enter；恢复后再次输入也没有可见页面响应。

原生 Dock 关闭请求已到达真实 `xdg_toplevel`，客户端随后 destroy 并撤销窗口。
主线程保存的上下文为 `exit_group(0)`、状态 DEATH=3，但进程组仍有 START=4 的
线程，未确认完整回收；不得把 START 误记为 OUT。最终通过普通 Run 打开系统启动器，
点击可见的“关机”条目，QEMU 和 guest 均返回 0，S5、EXT4 清理与只读 fsck=0
齐全，原盘不需要日志重放。停止盘再次验证 code 的原始哈希及本轮日志继承边界。
逐项结果为该轮 `post-stop-audit.json`，总体验收仍为 false。

第 86 轮从该干净磁盘副本显式添加原版 Chromium 的
`--enable-logging=stderr --vmodule=wayland_event_source=2`，继续检查焦点、键值解码
和事件分发；该选项只属于诊断启动命令，普通入口不会隐式继承。准备器六项回归
通过。该轮没有私有页面助手，输入试验期间没有 GDB 暂停。Quick Open 最终实际
显示，标签点击、全选及字符替换成功，但部分响应明显延迟。扩展在激活后自动打开
报告编辑器，第一次保存没有作用于原编辑器；重新选择 `hello.txt` 后保存成功。
实际文件为 `xj380edit86`，终端执行 `printf xj380term86 > p86` 后生成此前不存在的
`p86`，精确为 `xj380term86`，没有多余换行或重复字符。本轮扩展 PID 24、激活时间
`1795310273902`，读回及打开编辑器成功。未观察到 Chromium 的无焦点或键值解码
失败日志；这些正面结果不能反推所有迟滞都已修复。

原生 Dock 最大化及 VS Code 自绘还原按钮保留同一窗口，几何分别为
`(0,24,1280,657)` 与 `(64,64,1280,768)`。标题栏手势产生真实
`xdg_toplevel.move` 请求，但本轮没有核对到实际位移。Ctrl+Shift+N 创建第二个
独立原生 CSD 窗口和 Dock 项，内容仍在加载，未通过第二工作台验收。随后 Alt+Tab
预览没有完成提交，原生鼠标位置停止更新；额外 Alt 释放和 Enter 未能可靠恢复。

此时明确结束输入试验，再进行一次只读线程栈暂停采样；此前的编辑和终端结果
不受该暂停影响。图形、Wayland 和其他进程仍有活动，不能仅据此命名为死锁。
设备状态端口 `0x64=0x1d` 表明有键盘数据待取，LAPIC ISR/IRR 没有对应待处理中断。
诊断读取数据端口 `0x60` 得到 `0x8f`，对应 set-1 Tab 释放；消费它后中断计数继续
增加，但输入仍不稳定。后续有界消费积压字节属于宿主诊断恢复，不算普通交互或
驱动修复。现有证据尚未确定丢失 IRQ、共享控制器路由或读取顺序中的具体原因。

普通 ACPI 请求未完成关机，最终通过宿主 `quit` 结束本线程测试副本。虽然 QEMU
返回 0，仍保留 `guest_poweroff=null`、应用正常退出未验证。原始磁盘需要日志
重放，原样保存；仅在独立分区副本恢复后再次核对原版 ELF 哈希、编辑、终端与
扩展结果，副本只读 fsck 为 0。逐项记录为
`native-20261122-86-input-dispatch/post-stop-audit.json`，总体验收仍为 false。

独立 `ps2-pending-20261122/baseline_probe.py` 复用生产 PS/2 IRQ/worker 夹具，模拟
上述“控制器已有键盘释放和鼠标数据、没有后续 IRQ”的状态。现有 worker 在有界
32 次服务后仍未读取这些字节，失败断言及原源码哈希已保存。这是恢复路径缺口的
宿主证据，未证明真实来宾为何丢失中断；没有把模拟器端口读取当作产品修复。
后续恢复必须正确分流键盘/AUX 和命令响应，保持按下/释放及数据顺序，不从普通
worker 发送 EOI，也不能在控制器 spin lock 内执行 GUI、分配、等待或 VFS 操作。

另外确认了一个独立的中断上下文违规：PS/2 与 USB 的 Alt+Tab 按下、Alt 释放路径
直接执行窗口预览和提交，其中包含 GUI 操作。现在仅向现有快捷键队列提交动作，
由图形 worker 执行预览与提交。接受预览时为最终释放保留一个队列槽位，避免其他
快捷键填满队列后丢失提交；没有增加应用实例限制。生产函数的宿主 ASan/UBSan
回归在旧实现触发 worker 上下文断言，在新实现通过，覆盖两种键盘、左右 Alt、
重复键、延迟轮询、满队列和模态抑制。源码与证据保存在
`out/vscode/diagnostics/ps2-pending-20261122/`。

`tests/ps2_input_guest.cpp` 与 `tests/run_ps2_input_qemu.py` 另以两个真实原生 CSD
窗口测试 24 次 Alt+Tab 后的字符按下与释放，不暂停 CPU、不读取输入数据端口。
原冻结模块及修复模块均收到 24 次按下、24 次释放，并正常关机、只读 fsck 为 0；
焦点变化分别为 49 与 51 次。这说明轻量原生负载未复现第 86 轮停顿，也没有证明
该停顿的根因就是上述中断违规。该探针尚未独立验证鼠标投递。

通过冻结所有其他链接对象、仅重新编译键盘对象制作了修复前后的模块对照。
修复前对照与旧冻结产物、修复后对照与工作区新构建，分别匹配所有代码、数据和
动态元数据；各自差异仅为调试路径和 GNU build ID。两组实现之间包含键盘修复。
修复模块 SHA-256 为
`5b4b4efc42b21215bcc45469cb8a05ac6581cef8427e784ec848eef92beca6e1`；
`module-snapshot/` 保存全部输入哈希、编译/链接命令与 ELF section 比较，模块构建
通过。

普通冷启动准备器还会按本轮选项显式移除副本账户环境中继承的 `WAYLAND_DEBUG`，
仅显式请求追踪时写入一项 `WAYLAND_DEBUG=client`；保留其他设置及文件所有者和
权限，核对最终副本字节，七项准备器回归通过。源磁盘和实际用户设置不作修改。
这避免把“未请求追踪”误记为“实际未启用追踪”。

第 87 轮 `native-20261122-87-alt-tab-worker/` 从第 85 轮干净停止磁盘复制，使用
上述新模块、相同内核/Wayland/网络模块、四核和 8 GiB，经普通登录和可见 Run
执行原版程序。本轮没有私有页面助手、GDB 暂停、输入数据端口读取，也没有启用
Wayland 客户端追踪或 Chromium 输入追踪。源盘哈希及停止盘原版 code 哈希未变。
真实全选和键盘输入后保存，正常关机磁盘精确为 `xj380edit87`；原生 Dock 把同一
CSD 窗口从 `(64,64),1280×768` 最大化到 `(0,24),1280×657`，客户端重新排版。

终端输入 `printf xj380term87 > p87` 后，回显迟缓且出现额外的 `x`。没有提交错误
命令，随后 Ctrl+U 清空，停止盘没有 `p87`。保留的原生事件环表明该命令中的 `x`
只有一次按下和一次释放，不能据此认定驱动重复投递，也尚未区分协议发送、客户端
重复键及 PTY 路径的原因。本轮扩展宿主日志记录启动，但报告仍为第 85 轮旧激活
时间；当前 renderer 日志明确记录 ready 消息等待超过 60 秒，不能计为扩展通过。

本轮 VS Code 与轻量原生 Run 窗口双向 Alt+Tab 后，焦点分别匹配目标窗口，预览
正常撤下，鼠标移动到新位置，Run 输入框精确收到 `z87`。这没有复现第 86 轮
原生停顿，但不是两个 VS Code 工作台的通过证据；宿主内存余量下降后未增加第二个
重负载实例。切回 Code 后的 Quick Open 未确认可见，不能以原生焦点成功代替页面
响应成功。自绘关闭按钮未确认生效；原生 Dock 关闭随后移除了窗口，进程快照仍有
主进程和 START=4 线程，退出码及完整回收未通过。

最后经普通 Run 打开系统启动器并点击可见“关机”，在约 1,972 秒正常结束。
QEMU 与 guest 返回 0，S5、EXT4 清理和只读 fsck=0 齐全，原盘 clean、无需日志
恢复，未通过宿主强制结束。关机后本线程 QEMU 已不存在，宿主可用内存恢复。
逐项证据在该轮 `post-stop-audit.json`；总体验收仍为 false。

针对第 87 轮的延迟，新增可编译关闭的 Wayland 内存计时：原生回调只记录 TSC，
服务主循环记录请求处理、绘制、协议输出区间与实际 socket 写入；不在输入路径
打印日志，也不暂停来宾 CPU。固定所有其他链接输入后，关闭计时的构建与原冻结
`23ea…` 服务所有运行时区段完全一致，差异仅在调试信息；环缓冲区 ASan/UBSan
及分片发送计时分析回归通过。开启计时仅用于独立探针，不能替代普通应用验收。

独立 Linux 客户端用不可变共享像素连续提交 96 次 damage/commit，并接收真实
按下/释放。`320×200` 小窗口未复现大延迟；扩大到 VS Code 最大化时的
`1280×657` 后，已处理的事件在输出队列等待约 648 毫秒，期间服务先处理了一批
耗时约 644 毫秒的客户端请求。这里测得的是套接字完整写入时间，不是客户端页面
响应；没有据此把 VS Code 的重复字符根因直接归结为这一点。

现在核心增加 `feed_budgeted()`，按完整请求边界让出，保留有序字节和 FD 所有权；
原有 `feed()` 继续处理全部就绪请求。产品每个客户端每轮仅处理一个请求，处理原生
输入并冲刷所有受影响连接后，再继续客户端工作；不在活动请求或绘制回调中重入
协议核心。宿主 ASan/UBSan 覆盖请求配额、分片头、延后到达的 FD、错误和销毁回收，
完整核心及独立 libwayland 客户端互操作通过。普通沙箱中的互操作首次失败记录也
保留；同一用例在具备本地 Unix socket 权限的宿主环境通过。服务构建通过。

相同 Linux ELF SHA-256
`313946c7c2d11e19e4f0ce808fb5ddae26a822bfa385a2b5474dea53e61d1cdd`
在相同四核内核、软件图形模块和大窗口负载下，回调接收至完整 socket 写入的
最大计时上界从约 `718.214 ms` 降为 `22.740 ms`，输出队列等待从约
`648.465 ms` 降为 `0.128 ms`。两轮均收到 4 组按下/释放，正常关机、S5 标记、
只读 fsck=0、原盘 clean 且不需要日志恢复；部分轮次未捕获最终 EXT4 串口尾行，
不将该尾行记为已观察。证据在 `out/vscode/diagnostics/wayland-input-fairness-20261122/`
的 `guest-comparison.json` 与原始计时记录。TSC 换算来自单调时钟调用括区，不等同
IRQ 入口延迟，也没有直接测量客户端处理完成。

运行器支持 `--keyboard-load --capture-input-timing --max-native-write-delay-ms 500`
把完整写入上界设为独立回归门槛，缺失时钟或未完成的分片发送不能计为通过。
第 88 轮以关闭计时的普通服务
`386ba92c7a0911ea58c7aa722b0659bea00ea65dc483116c422febd1bedadbda`
重跑原版 VS Code，保留普通登录、Run、扩展及独立网络进程。实际显示单套 CSD
标题栏，经真实选区输入、保存，正常关机后的磁盘精确读回 `xj380edit88`；原版
224,001,272 字节 ELF 的 SHA-256 不变。Dock 最大化保持同一原生 CSD 窗口，几何
从 `(64,64,1280,768)` 变为 `(0,24,1280,657)` 并重新排版。

终端命令 `printf xj380term88 > p88` 在输入后超过两分钟才完整回显，未发送 Enter，
取消输入未确认；停止磁盘中 `p88` 不存在。原生事件环在该区间接收并消费了完整
按下/释放序列，但这不证明客户端处理完毕。扩展报告仍是源磁盘旧时间戳；本轮
renderer 日志明确报告扩展宿主 ready 超时，并有 PTY 宿主心跳和 shell 环境超时。

非暂停 HMP 采样核对冻结 ELF 的 DWARF 布局后，观察到服务输出队列为空，两端
Unix 流的读写序号及 head/tail 分别相等。该采样不是原子的，不能证明完整历史或
客户端完成事件处理；它没有显示采样时存在持续的显示通道积压。保存的线程上下文
显示 poll/epoll/futex 路径；这些是历史 TCB/系统调用帧，不当作正在执行的 CPU 指令。

自绘还原和关闭按钮未取得独立成功证据。之后发送原生 Dock 关闭请求，窗口最终
撤下；不能仅据先后操作断定是哪次请求完成了关闭。撤下后的完整进程列表采样中，
浏览器主线程为 DEATH，所属进程仍有 START 线程，两个 zygote 也仍存在，因此不计
完整应用回收或正常应用退出码通过。系统 Launcher 的“关机”结束来宾，观察时长
`1972.108 s`，QEMU / guest / 只读 fsck 均为 0，S5、EXT4 清理、原盘 clean 位齐全，
无需日志恢复。证据为 `native-20261122-88-wayland-fairness/post-stop-audit.json`；
本轮始终没有私有页面助手、GDB 暂停、输入追踪、服务计时或设备数据端口干预。

随后同一普通服务的独立四核键盘回归收到准确的 50 键、100 次按下/释放与 Ctrl+P，
正常 S5 关机、只读 fsck 为 0、原盘 clean 且无日志恢复。探针 ELF SHA-256 为
`6aad117bd97fae896ca5b11ca30b5421e5b98aa5ed4e5986588d489112a11a4e`，
证据位于 `wayland-input-fairness-20261122/wayland-keyboard-fairness-4-20261122/`。
该回归验证线协议输入完整性，不替代原版应用交互或性能验收。总体验收仍未完成；
下一步检查应用进程通信与退出回收。本次没有引入第三方实现或新增链接依赖。

针对第 87/88 轮退出后仍保留 START 线程，生产终止函数的宿主回归复现了一个
独立缺陷：只有系统调用边界、没有受保护操作计数的等待线程被唤醒为 START 后，
整个进程却已被标为终止，无法再调度它完成退栈。现在终止进程前，在原有线程列表
和终止元数据锁内检查所有边界是否退出；已进入的边界及受保护操作可完成后续收尾，
拒绝新的工作进入。宿主回归覆盖 zombie / 延迟回收、有无受保护请求者、嵌套调用，
以及两个线程并发返回只发布一次退出记录，没有新增 PCB/TCB 字段。

中间固定内核 `eec88d2a2b1806b49824f8f0434e652aa1d22ffbbd1714599dd72acde11e68d6`
的四核 Linux ABI 25 项通过，单核在 `linux_unix_message.c:129` 失败：waitpid 已返回，
子进程文件锁尚未释放。生产 wait/reaper 夹具也复现了提前领取未清理 zombie 的问题。
现在 wait4 仅在描述符清理完成后领取退出结果，保留原生孤儿回收的独立状态转移；
清理就绪时再次发送 SIGCHLD，避免早到的信号产生 WNOHANG=0 后没有后续唤醒。
就绪发布与通知期间持有进程列表的生命周期锁，释放后不再访问可被收集的 PCB。

相关五组 ASan/UBSan 回归及完整 `ninja all` 通过。当轮固定内核 SHA-256 为
`fb6308d1f4757c0d3951332316fe279fbe7702f57eda0ddaf92dd91cbce0145e`。
同一 Linux ELF `b10595454bcf0e83d66f089f9e923bc232eb03632ed9b1848cbe8641c4c8b549`
在单核和四核通过全部 25 项，包括上述文件锁退出用例；两轮 QEMU 退出为 0，
停止磁盘只读 fsck 为 0、clean 且无需日志恢复。单核 S5 串口标记未观察到，单独
保留该日志缺口；不把运行器的退出码当成实际观察到该行的证明。来源、旧失败与
新通过记录位于 `termination-boundaries-20261122/`。原版 VS Code 的新一轮窗口、
终端、扩展与退出回收尚待复验，不能据此将第 88 轮提升为总体验收通过。

第 89 轮在测试冷启动工具首次支持内核替换时，根分区为新内核，EFI 分区仍为旧
`4316f3...` 内核及绑定。系统以 `ROOT: STOP - bound root rejected error=-117` 拒绝
启动，尚未执行登录或 Code；随后只对本线程停止在该阶段的 QEMU 发送宿主 quit。
该轮 QEMU 退出 0、只读 fsck 0，但 `guest_poweroff=null`，明确记为
`BOOT_BINDING_REFUSED`，不计正常系统关机或应用结果。源第 85 轮磁盘哈希未变。

冷启动工具现在在显式替换内核时，同步克隆镜像中已有的 EFI 内核副本及其 CRC32C
绑定，保留 GPT GUID、文件系统 UUID、启动器和原有内核路径布局；分别读回原生内核、
EFI 副本、绑定及启动器后才启动。真实 GPT/ext4/FAT 夹具的八项测试通过，覆盖单副本、
已有第二副本、未替换原生内核的拒绝，以及损坏绑定时不写入另一内核。未修改系统
校验逻辑或提供绕过。后续原版应用测试仍从第 85 轮干净停止磁盘重新克隆。

第 90 轮 `native-20261122-90-bound-exit-cleanup/` 已通过绑定校验并完成普通登录，
但尚未提交 Code 启动命令，来宾堆便扩展到 2048 MiB 上限并进入 `PAGE_FAULT`。
运行框的精确读回与预期命令不符，输入器正确扣留 Enter。完整进程采样没有 Code；
登录进程仍有带退出请求、边界深度为 1 的消息线程，保存的调用栈位于 `pipefs_read`。
崩溃报告确认 CPU 已停；随后对本线程 QEMU 发送宿主 quit。停止磁盘的只读 fsck
虽为 0，但需要日志恢复，`guest_poweroff=null`，不能算正常关机。源盘未变，编辑
文件、扩展报告均仍为继承值，`p90` 不存在。该轮明确记录为启动应用前的内核失败。

管道宿主对照进一步复现：旧生产等待循环不响应取消；与管道就绪无关的重复唤醒
会遗留旧等待节点，再登记新节点。现在读写等待检查同一退出/信号标记，每次返回
均在管道锁下撤销仍挂接的节点。调用者和挂接/已摘下的唤醒列表各持私有引用，
避免调用者已返回而唤醒者尚未完成时提前释放；分配、回收和唤醒仍在自旋锁外。
没有修改公开管道节点前缀、PCB/TCB 布局或模块回调 ABI。

`pipe-cancellation-20261122/` 保存旧源码失败、新代码五组生产 ASan/UBSan 回归和
完整构建。新冻结内核为
`e2f7778e19a12b0ad429e8b8ad871b06c2614684e6d2dc8aa7019ed304bf4f33`。
同一上述 25 项 Linux ELF 在新内核的单核、四核通过；停止磁盘只读 fsck 为 0，
clean 且无需日志恢复。单核仍未观察到 S5 串口行，四核观察到。

第 91 轮 `native-20261122-91-pipe-cancellation/` 使用该内核、普通服务和原软件
图形模块，从干净第 85 轮源盘启动。普通登录进程已回收；启动前、输入命令期间和
Code 加载后的堆采样均为 256 MiB，全程没有堆扩展拒绝记录。原版工作台和单套
CSD 标题栏实际显示，同一原生窗口经过 Dock 最大化、最小化、恢复并正确重排。
新扩展报告时间戳为 `1795324637979`，读回和打开编辑器均通过；其 PID 恰好仍为
25，故以时间戳和本轮文件核对判定，而不以 PID 判定。

本轮实际交互仍未通过。PTY 心跳及渲染器请求出现超时；切换标签、Ctrl+A、Ctrl+P
及自绘关闭没有取得及时、独立的可见响应。扩展初始化还主动打开了报告，改变了
编辑焦点；未向未确认的目标输入替换文本或执行终端命令。停止磁盘的 `hello.txt`
仍为继承值 `xj380edit74`，`p91` 不存在，不计编辑保存或终端通过。

有界非暂停采样中，原生事件已消费，键盘/指针对象存在、焦点表面为 3，CSD 几何
偏移为 `(0,0)`，鼠标坐标与最大化后的客户区相符；服务输出和双向 Unix 流队列
未见积压。这些是非原子快照，不能证明客户端已处理输入，也不构成延迟根因证明。
随后原生关闭请求之后窗口撤下；此前也已发送自绘关闭，不将结果单独归因于其中
一次请求。主 Code 进程为 ZOMBIE、FD 已清理、边界深度为零，仍保留其他 Code、
Copilot 进程及 zombie，完整应用回收未通过。采样还显示 Code 的父进程是已退出的
原生 Run；该父子回收链需独立检查，不能仅凭窗口消失认为全部进程已释放。

本轮通过原生 Launcher 正常关机，观察 `1864.012 s`，S5、QEMU/guest 退出 0、
只读 fsck 0、磁盘 clean 且无需日志恢复均已核对；未观察到 EXT4 清理串口行，
单独保留该缺口。源盘和原版 224,001,272 字节 Code ELF 哈希未变。没有私有页面
助手、GDB 暂停、输入追踪或服务计时，仍使用软件图形和关闭 Chromium 沙箱的测试
参数；总体目标保持未完成。核对见本轮 `post-stop-audit.json`。

随后新增原创的 `tests/linux_vscode_event_loop.{c,js}` 诊断：同一个 ELF 启动器、
脚本及未修改的 Code 程序，在宿主和四核来宾中以 `ELECTRON_RUN_AS_NODE=1` 执行。
20 次计时器、两个真实工作线程的 64 次共享原子计数/回复、子进程 64 次 IPC 和
128 KiB 异步文件读写均通过。来宾约 5.30 秒完成，最长计时器迟到约 2.71 秒；
测量包含并发启动线程和子进程，不能将该值单独解释为稳定运行时的唤醒延迟。
这只验证这些 Node 路径，不证明 GTK/Wayland 事件泵、Chromium Mojo 或图形交互。

证据在 `event-loop-20261122/`。报告位于运行时 tmpfs，由本轮原生协调器读取并
逐行输出到串口；停止后不能从根盘恢复该临时文件，异步文件测试也不计 ext4
持久化验证。四核来宾 S5、退出 0、只读 fsck 0、磁盘 clean 且无需日志恢复均通过。
首次准备镜像误用了 RAM 支持的 `/tmp`，空间不足且尚未启动来宾，单独保存为
准备失败；重试使用磁盘目录。运行器新增显式 `--live-parent`，后续大运行库镜像
应明确选择 Linux 磁盘路径。未新增第三方实现或链接依赖，Code 包仍限本地验收。

上文 capabilities 的最小兼容行为对照公开的 [capget/capset ABI](https://man7.org/linux/man-pages/man2/capget.2.html)
和 [Chromium 能力集调用](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/sandbox/linux/services/credentials.cc)。
实现和探针为原创代码，没有导入上述项目的实现或引入新依赖。

随后在 Node 诊断中加入工作线程、子进程监听器与首次往返的就绪屏障，分别记录
同步创建阶段和稳定运行阶段。`event-loop-ready-20261122-{1,4}/` 使用同一启动 ELF
和脚本；单核/四核的创建阶段约 7.42/4.25 秒，其中 fork 调用约 5.92/2.18 秒。
屏障之后，20 次计时器的最大迟到约 21.7/10.5 ms，子进程 IPC 最大回复时间约
25.2/14.8 ms。两轮四项通过、正常退出，停止磁盘 fsck 为 0、clean 且无 journal
恢复标记。原始阶段合并测量仍保留，不用稳定阶段的新值覆盖旧值；这些有限负载
没有证明 GTK、Chromium 或原版窗口输入可用。

原创 `tests/linux_glib_event_loop.c` 使用公开 GLib ABI 声明，动态运行已存在的本地
验收库。`glib_probe_runtime.py` 复制并核对实际 DT_NEEDED 闭包，使宿主与来宾使用
相同 GLib、PCRE2、libc 和 loader 字节，而不是宿主系统的另一版本。GLib 为
LGPL-2.1-or-later，仅作为独立 Linux 诊断进程的动态运行库；没有将其实现导入或
链接到 Apache 内核和闭源产品，既有本地验收运行库不因此获得发布许可。

相同 GLib ELF `f3b1c006b44a00c93a467d6686ad9330bd05d4beaab8ebe5139213750b888951`
在 Linux 宿主通过，在旧 `e2f7778...` 内核四核来宾两次未正常结束。非暂停 HMP
快照显示主线程处于 `recvfrom(fd=3, size=16, flags=0x40)`，底层空 Unix 流仍在等待，
工作线程在 ppoll、发送线程已退出。两轮因运行器超时被结束，保留
`guest_poweroff=null` 和原盘 journal recovery 位，不能计正常关闭。证据在
`glib-event-loop-20261122-4{,-observe}/`。

源码确认流式 sendto/recvfrom 直接把 Linux 消息标志交给检查 O_NONBLOCK 的原生
后端；已有 recvmsg 和 record 适配器有转换，缓冲区入口却没有。现在用独立缓冲
适配器转换每次调用的 MSG_DONTWAIT，保留文件及其 dup 的状态；同时处理 PEEK、
WAITALL、部分结果、EOF、用户复制失败和 NOSIGNAL。普通缓冲区接收丢弃的 SCM_RIGHTS
在端点锁外释放，窥读只释放额外引用。没有改变原生全局 MSG 常量或 provider ABI。
行为依据公开 [recv(2)](https://man7.org/linux/man-pages/man2/recv.2.html) 和
[send(2)](https://man7.org/linux/man-pages/man2/send.2.html)，实现没有复制 Linux 源码。

独立 `linux_unix_buffer_flags.c` 在 Linux 通过；同一 ELF 的旧内核四核对照在
`empty blocking FD must return EAGAIN` 失败，延迟子进程解除错误等待后正常退出、
关机，停止盘 clean 且无恢复标记。固定新内核的单核/四核五项均通过，生产适配器
ASan/UBSan/泄漏检查、原 Unix socketpair/图形 IPC/文件操作作用域回归及完整构建
通过。新内核上的原 25 项 Linux IPC 也通过。归档为
`unix-buffer-flags-{baseline,fixed}-20261122-*`、`unix-buffer-flags-ipc25-20261122-4/`
和 `unix-buffer-flags-20261122/`，各轮停止盘 fsck 0、clean 且无恢复标记。
该 ELF SHA-256 为 `b2cbf7ebd6d707df751e5a08ef4e5a0cc5361a8b07012220ee44988eed2d7d9d`；
随后仅换行调整测试源码，重新编译确认 ELF 字节完全相同，原冻结源码和哈希仍保留。

上述同一 GLib ELF 在修复后单核、四核均完成 socket/eventfd、跨 context 调用、
20 次计时器及线程清理，正常关机且停止盘检查通过；计时器最大迟到约 12.5/9.6 ms。
运行库版本为 2.88.3，完整哈希与依赖清单在每轮 `glib-runtime-identity.json`。
这证明该 GLib 探针的阻塞故障已修复，尚未证明它是原版 VS Code 所有延迟的根因。
冻结内核 SHA-256 为
`61a6a435a7dc643d2a52ec5139827c63a3e4aeefd20a8618a680c9397d84fa0c`。
第 92 轮从第 85 轮干净源盘以普通入口复验；图形、Wayland 和网络模块仍为前轮
冻结版本，配置 6 GiB 内存并保留宿主压力监控。实际显示完整工作台和单套 CSD，
同一原生窗口经过最小化、恢复和最大化，最终几何 `(0,24,1280,657)`。首次尝试
最大化时点击了最小化菜单项，原始 `max92.json` 保留该实际状态；后续
`actual-max92.json` 和画面证明真正的最大化，不将误点命名当作操作成功。

观察 `572.522 s` 时宿主可用内存约 804 MiB、剩余 swap 约 377 MiB，来宾 QEMU
RSS 约 5.72 GiB、swap 约 743 MiB，命中既有内存保护。运行器结束本线程 QEMU，
保留 `HOST_MEMORY_PRESSURE`、宿主退出 -9、`guest_poweroff=null`，没有 S5。
只读 fsck 为 0，但原盘 journal recovery 位仍为真，不能称为正常关机或直接用作
新一轮干净源盘。原版 Code 224,001,272 字节哈希不变，没有内核堆扩展拒绝记录；
`hello.txt` 仍为 `xj380edit74`，没有 `p92`，扩展报告仍是继承时间戳，不计本轮
编辑、终端或扩展激活通过。证据在第 92 轮 `post-stop-audit.json`。

第 93 轮重新克隆干净第 85 轮源盘，显式比较
`--disable-extension GitHub.copilot-chat`；原版随包 CLI 确认该选项接受扩展 ID，
保留普通扩展宿主与本地验收扩展，没有改动应用字节。它用于区分可选附加负载，
不代表已经确定 Copilot 为内存根因，也不作为完整扩展能力通过。实际输入命令和
246 字节命令已逐字核对后提交；选项是否实际停用该扩展尚未独立确认，继续保留
宿主内存保护。

第 93 轮也于 `552.324 s` 触发宿主内存保护，退出 -9、无 S5、原盘 journal 需恢复。
原版程序、继承的编辑文件和旧扩展报告均未变化，没有发送替换文本或终端命令。
只读采样时来宾 allocator 尚有约 3.55 GiB 空闲物理页、内核堆为 256 MiB；这不是
峰值采样，不能据此否定其他时段的压力。VMA 的 vm_used 是虚拟记账，不是 RSS，
没有把 TB 级 V8 地址保留范围误计为实际驻留内存。该对照未确定 Copilot 的因果关系。

宿主 QEMU 10.2.1 的独立暂停实例显示默认 TCG 翻译缓存容量为 1,073,577,984 字节；
显式 `-accel tcg,tb-size=64` 时为 66,945,024 字节。容量不等于已驻留的物理页。
这是公开的 [QEMU 缓存配置](https://www.qemu.org/docs/master/system/invocation.html)，
证据在 `unix-buffer-flags-20261122/host-tcg-capacity.json`。没有更改宿主设备权限
或账户组；当前身份不能直接打开 KVM，非交互 sudo 也要求认证。
第 94 轮以相同源盘、原版程序、普通扩展和相同来宾组件启动，仅显式限制宿主 TCG
缓存为 64 MiB，继续保留 6 GiB 来宾和内存保护。该轮实际显示工作台、已有文件与
终端提示符，同一受管理 CSD 窗口最大化为 `(0,24,1280,657)`。观察 2,589.331 秒后
通过真实系统 Launcher 正常关机：QEMU/guest/只读 fsck 均为 0，S5 与 EXT4 清理
标记齐全，原盘 clean、无 journal recovery；没有触发宿主内存保护。容量限制与
单轮未触发保护不能证明驻留内存节省，更不能证明修复来宾内存泄漏。

该轮主进程 PID 5 后来以 0 退出、成为已排空 FD 的 zombie，原生窗口仍曾结构性存在。
窗口由独立 Wayland 服务承载，残留画面不能证明原版应用仍存活。较早的主进程存活
采样期间导航响应未确认；较晚的终端文本输入没有紧邻的存活检查，可能与主进程
退出交叠，因此没有发送 Enter，也不把它作为有效的 PTY 失败对照。`hello.txt` 和
扩展报告仍是继承内容，没有本轮编辑、终端文件或新扩展激活通过证据。客户端关闭
和 Dock 关闭均曾请求，无法仅凭退出码判定是哪次请求生效；完整应用回收仍未通过。
`native-20261122-94-bounded-tcg/post-stop-audit.json` 保存上述边界，原版 Code 哈希、
冻结组件和第 85 轮源盘均再次核对未变。后续客户端输入前增加只读主进程存活检查；
该检查不代表工作台就绪，也不保证随后的持续存活。

独立 `tests/linux_parent_death.c` 又确认了一项兼容缺口：未实现的 `prctl` 操作目前
返回成功。相同 ELF SHA-256
`22bf069fd5f87724e8dffe6b188bf95a68deae76266e27600bd9dcb42508b512`
在宿主 Linux 通过设置/查询、错误、fork/exec 及父进程死亡通知与收养四项，在上述
固定内核的四核来宾于首项 `GET must write initial setting` 失败。失败来宾正常 S5、
guest/只读 fsck 为 0、原盘 clean 且无需恢复；证据为
`parent-death-baseline-20261122-4/post-stop-audit.json`。这尚未实现父进程死亡信号，
也没有证明它造成 VS Code 窗口残留；不能用这一独立失败替代应用根因证据。

随后以不调用 `prctl` 的原创 `tests/linux_orphan_adoption.c` 隔离收养时机。相同 ELF
SHA-256 `39ec3a57048787ca66dc7197608ee81876e4bf9227f5e0a8cefc1f4f8260bc4c`
在 Linux 连续八次确认：父进程退出后，即使祖父进程尚未 wait 收集父进程，子进程
也已被收养；父进程退出码 13 仍能稍后完整读回。旧固定内核在
`adoption must precede parent collection` 失败并正常关机。

现在退出线程全部离开 CPU、内核操作和准备期均已结束、描述符清理完成后，回收器
在父进程自身仍有 drain pin 时转移现有子队列节点，不再等待祖父最终收集它。
父进程本身仍保持可等待状态；已退出的孤儿交给回收器，存活的孤儿保持运行。
短持锁区内不分配、释放、发信号或执行 VFS；直接收集与该路径共用节点转移规则。
`getppid` 读取原子发布的数字 PID，避免跟随可能同时被释放的旧父 PCB。
没有增加 PCB/TCB 字段，也没有实现父进程死亡信号或 subreaper。

修复后单核、四核相同 ELF 各通过八次，父进程等待和退出码仍正确；原有四核
IPC 25 项、Unix 标志 5 项与真实运行库 GLib 4 项均通过。五轮修复后来宾全部 S5、
guest/只读 fsck 为 0，原盘 clean、无 journal recovery。证据为
`orphan-adoption-{fixed,ipc25,unix-flags,glib}-20261122-{1,4}/`；六组生产路径
ASan/UBSan 回归、完整构建与选定 DWARF 偏移核对保存在 `orphan-adoption-20261122/`。
新冻结内核 SHA-256 为
`8fde2e617204331063a0dd7c1841b378ad65c8fa89fd68fb0dbfd41fc34b08be`。
第 95 轮普通桌面复验仍需单独证明应用交互与实际回收，不能由独立探针推定通过。

第 95 轮 `native-20261122-95-orphan-adoption/` 已在普通启动中观察到实际收养：
Run PID 4 仍是 cleanup=2 的 zombie，存活的 Code PID 5 已转到系统回收器 PID 0。
原版工作台实际显示，同一 CSD 窗口经原生 Dock 最大化到 `(0,24,1280,657)`。
每次客户端操作前后检查主进程存活；hello 标签点击和 Ctrl+P 后没有确认到界面
响应，因此未发送替换文本或终端命令。服务输入环读写均为 27、键盘与指针焦点为
表面 3、修饰键为 0、内容偏移为 0；这些只证明该采样处未积压，不证明应用处理了输入。
本轮扩展宿主 PID 26 已启动，采样仍在 futex/epoll 等待，项目报告却仍是继承时间戳。

单次点击可见 CSD 关闭按钮后的首个样本仍有主进程；随后运行器返回 143、QEMU
消失，原因尚未确定，宿主 boot ID 未变。最后 RUNNING 检查点为 1,453.561 秒，
没有已记录的宿主内存保护触发。停止盘只读 fsck 为 0，但 journal recovery 为真，
没有 S5/EXT4 关机清理，不能计为正常退出。原版 Code、固定组件和第 85 轮源盘
再次校验未变，hello 与扩展报告仍为旧内容；本轮标为 `INTERRUPTED_RUNNER`，
关闭效果和完整回收未验证。证据为该轮 `post-stop-audit.json`，不复用此盘作干净源盘。

普通桌面运行器现捕获 SIGTERM/SIGINT，原子发布 `INTERRUPTED_RUNNER` 与信号编号，
再执行原有 finally 清理自己创建的子进程。Linux 下在创建 QEMU 后，通过
`sigtimedwait` 记录实际信号的发送 PID、UID、信号代码及短进程名，转交既有主线程
取消处理；子进程不继承观察器的临时信号掩码。接收器故障会标明本地取消原因并
退出，正常结束恢复原掩码。运行器不忽略取消、不推断发送原因、不将强制清理标为
正常关机，也不抹去已经验证的 guest 退出事实。真实 SIGTERM/SIGINT、子进程回收、
信号掩码恢复和接收失败的 5 项宿主回归通过，10 项冷启动工具回归通过。这项改进
不能反推历史中断原因，也不保证外部中断不再发生。

KVM 后续权限核对发现：账号已加入 kvm 组，但长期会话仍保留旧组列表。通过
`sg kvm -c '…'` 启动的新子进程在 UID 1000 下已能打开设备，没有修改全局权限
或账户配置。上述固定新内核在真实四核 KVM 下又通过 IPC 25 项、收养 8 项、
Unix 标志 5 项与相同运行库 GLib 4 项；均为 guest/只读 fsck 0、S5、原盘 clean
且无需 journal recovery。归档为 `kvm-{orphan-kernel-ipc25,orphan-adoption,
unix-buffer-flags,glib-event-loop}-20261122-4/`。第 96 轮重新从干净第 85 轮源盘
使用 KVM、普通扩展与原版参数启动；该轮之后已确认宿主 boot ID 改变，结果为
`INTERRUPTED_HOST_RESTART`，没有可见应用窗口证据。只读 fsck 为 0，但原盘需要
journal recovery，不能计作正常关机或启动通过。

第 97 轮 `native-20261122-97-kvm-session/` 使用同一干净源盘、冻结内核、服务和
软件图形模块，经普通 Run 入口启动原版应用，保留默认扩展。实际完成 hello.txt
全选、替换为 `xj380edit97` 和保存；停止后的原盘读取确认这 11 个字节，原版 Code
SHA-256 与源盘均未变化。一次 CSD 关闭按钮点击之后，原生窗口消失，PID 5 已从
进程表移除，串口明确记录该主进程释放；未捕获其准确退出码。仍有 Code 辅助进程、
Copilot runtime 及其僵尸子进程，不能宣称整个应用回收完成。

本轮终端显示恢复的旧提示符和 shell 连接丢失提示，两次输入都未确认完整回显，
没有按 Enter，也没有生成终端输出文件。本地扩展报告时间仍为继承的旧值。
关机 Launcher 打开过晚，现有 1800 秒观察器先强制结束了 QEMU；无 S5，原盘需要
journal recovery。虽然编辑字节已经落盘，本轮仍不满足正常关机及合并验收。
详见该轮 `post-stop-audit.json`。后续必须提前保留正常关机时间。

终端路径检查发现旧 `setpgid` 直接写 `pcb->pid`，旧 `setsid/getsid/getpgid` 也未
保存独立会话/进程组。原创 `tests/linux_process_identity.c` 在宿主 Linux 通过
PID 不变、继承、错误处理、创建会话、按组等待、会话隔离、exec 与按组信号八项；
旧冻结内核在 PID 不变检查失败。现已分离 PID、PGID 和 SID，并让信号、wait、
procfs 与 PTY 前台组使用实际身份；原生创建和 fork 继承组/会话，成功 exec 保留
身份并使父进程后续 setpgid 返回 EACCES。按组 kill 保持列表生命周期锁、权限检查
与真实成员选择；waitpid(0) 捕获入口时的组，不能误作 waitpid(-1)。
第一版修复在第八项暴露信号退出状态差异：SIGTERM 到达后被报告为普通 exit(143)。
最终实现通过原有终止发布路径携带独立的内部原因，Linux wait4 区分信号与正常
退出；用户 exit 值先截为八位，原生 IPC 仍按原有 128+signal 形式展示。

最终同一 ELF SHA-256 为
`bd7a38974fb3bd29c3b0e0e85732ebed230c679612742df7f6b6bbbc109ea09e`，
在 Linux、单核 KVM 和四核 KVM 全部通过。两种来宾均为退出 0、S5、只读 fsck 0、
原盘 clean 且无需 journal recovery。归档为
`process-identity-signal-{baseline,fixed}-20261122-{1,4}/`；旧内核与中间信号状态失败
证据均保留。最终内核 `process-identity-20261122/process-identity-signal-kernel.krl`
SHA-256 为 `ae765393fdd3d069b099845258de4fd39b4898852dd9a29ceed379113713c7f6`。
相关生产 ASan/UBSan 与既有偏移核对通过，内核目标构建通过；全量构建仍在另一线程
当前 Intel 显卡代码的 bool 指针/引用不匹配处失败，未修改该驱动，验收保持冻结模块。

同一最终内核下，未修改的 Electron 43.8.9 完成 shell 输出、Node 子进程和 detached
登录 shell 三项（`process-identity-child-runtime-20261122-4/`）；guest 约 13.0 秒
正常结束，原版 ELF 不变、只读 fsck 0、原盘 clean 且无需 journal recovery。
这只验证运行时路径，不证明图形终端，亦不能将 KVM 下的耗时改善单独归因于本次修复。
完整控制终端所有权、孤儿组停止/继续通知、WUNTRACED/WCONTINUED、PDEATHSIG 仍未
补齐；不将此项表述为完整 POSIX 作业控制。该差异尚未证明是 VS Code 终端问题的全部原因。

第 98 轮 `native-20261122-98-kvm-session/` 从相同干净源盘、默认扩展、普通登录和
Run 入口复验上述最终内核。实际显示单套 CSD 工作台并由原生 Dock 最大化；编辑
保存 `hello.txt` 为 `xj380edit98`，正常关机后的原盘确认该 11 字节。原版 Code 和
第 85 轮源盘哈希保持不变。本轮在约 1,824.5 秒经可见原生启动器关机，QEMU / guest /
只读 fsck 均为 0，S5、原盘 clean 且无需 journal recovery；无宿主强杀。

本轮点击新建终端、确认焦点和完整回显后执行了 `echo 98>p98`，shell 返回提示符，
项目出现空 `p98`。**这条测试命令写错了：98 紧邻重定向符时是 FD 编号，空文件是
Linux 上的预期结果，不能证明 payload 写入失败，也没有完成预期的内容写入验收。**
宿主原样命令已对照确认；修正命令为 `printf xj380tty99 > p99`，待下轮真实 GUI 复验。
本地扩展命令虽出现在面板并已请求执行，关机后报告仍为源盘旧时间，不能通过。
主日志仍有 shell 环境解析超时和 PTY 心跳错误。

单次 CSD 关闭后的快照仍有主进程和窗口；随后独立选择原生 Dock 关闭，窗口撤下，
关机前 PID 5 已移除且串口记录实际释放。两次请求后回收不能单独归因于 CSD。
Code7 辅助进程仍被收养在 kernel 下，完整应用回收未通过。相较于第 97 轮，本轮
补齐了实际正常 S5，但尚未满足终端内容、扩展和完整关闭的合并验收。
原始磁盘、操作与只读审计保存在该轮目录；主进程/扩展/PTY 的关闭等待样本也已保留。
仅核对公开 [进程组 ABI](https://man7.org/linux/man-pages/man2/setpgid.2.html)、
[会话 ABI](https://man7.org/linux/man-pages/man2/setsid.2.html) 和
[信号选择 ABI](https://man7.org/linux/man-pages/man2/kill.2.html)，未导入上游内核实现。

### 中断恢复后的管道读取修复

继续第 98 轮后的原版运行时并发诊断，定位到
`OpenXJ380/kernel/syscall/sys.cpp` 的管道用户缓冲区适配器：后端返回负 errno 时，
旧代码只识别 `VFS_STATUS_FAILED`，将 `-EINTR` 转为巨大的无符号拷贝长度。
现在在用户拷贝之前传播所有负返回值，保留旧 VFS sentinel 的 errno 转换，
并在释放 bounce buffer 前保存错误。未修改管道等待、调度或应用本身。

中断时留下的生产函数回归先在旧代码复现失败，修复后 ASan/UBSan 通过；管道等待、
FD 生命周期和文件 I/O 边界回归共 7 项通过。生成 Ninja、内核构建和完整
`./ninja -f build.ninja all -j8` 均通过。冻结的新内核 SHA-256 为
`312a8287739042c21e995d5297e6abcf95a2ef53964a9bb579051d018a97bd60`。

新增 `tests/run_unix_message_qemu.py --pipe-signal`，同一独立 Linux ELF
`6ffa056cc3187340e9f088200dd1d5d0380940525efd9058a517e944143a5f88`
在 Linux、修复内核单核/四核 KVM 中通过 4 轮：信号打断、边界缓冲区不变、
随后实际读出数据和 EOF，并覆盖高 FD 分配及 dup。旧冻结内核在 EINTR 检查失败。
三轮来宾均退出 0，只读 fsck 为 0，原盘 clean 且无需 journal recovery；
单核串口没有保留 S5 文本，因此其 `s5_serial_observed=false`，不补记缺失标记。

原版 Electron 并发脚本在修复内核、四核 KVM、4 GiB 下通过全部 3 组、28 个
子进程（16 个 shell、4 个 Node、8 个混合 detached）；约 38.3 秒正常结束，
原版 ELF 哈希不变、S5、只读 fsck 0、原盘 clean 且无需 journal recovery。
2 GiB 的首次复验已越过旧中止位置，但在并行 Node 阶段发生来宾 OOM/WSOD；
保留 FAIL 和停止记录，其磁盘需要 journal recovery，不能记作正常关机。
运行器增加显式 `--memory-mib`，没有降低并发数或限制应用实例。

紧凑证据位于 `out/vscode/diagnostics/continued-pipe-20261122/`，完整磁盘位于
`/home/guoqifish/xj380-vscode-diagnostics/continued-20261122-pipe-signal/`。
独立运行时通过不等于 VS Code 图形终端通过；普通桌面、全新用户配置的合并复验
继续单独记录。本轮没有新增链接依赖或导入第三方实现。

普通桌面运行器将大镜像置于指定的 Linux 磁盘目录，按五秒记录宿主可用内存、
交换空间和本线程 QEMU 的 RSS/Swap。在宿主可用内存低于 1 GiB 且空闲交换空间
低于 512 MiB 时，仅停止本线程测试，并保留 `HOST_MEMORY_PRESSURE` 及强制结束
记录；这不属于应用正常退出，也不是在操作系统中限制应用实例数。

## 数据路径与所有权

```mermaid
flowchart TD
    V[Linux VS Code / Electron] -->|Wayland| W[用户态 Wayland 服务]
    X[Linux X11 应用] --> XW[独立进程 Xwayland + XWM]
    XW --> W
    W -->|每个顶层窗口| N[XJ380 原生窗口 / 输入 / Dock]
    V -->|memfd + mmap + SCM_RIGHTS| B[共享缓冲区]
    B --> W
    N --> C[现有原生合成器]
    C --> S[软件显示路径]
    C -.后续导入缓冲区 / 同步.-> G[其他工作流的 GPU 接口]
```

Linux ABI、FD、映射和进程生命周期放在 OpenXJ380；协议服务和产品窗口集成放在
XJ380 用户态。服务必须通过受检验的 syscall / xapi 调用操作窗口，不把内核图形对象
指针暴露给 Linux 应用。每个 Wayland `xdg_toplevel` 或 X11 顶层窗口分别对应一个
原生窗口，保留标题、应用标识、焦点、移动、缩放、关闭和 Dock 归属。弹出菜单和
子表面遵守父窗口的相对坐标、堆叠和生命周期。

客户端绘制自己的内容。原生桌面管理窗口和最终合成；图形服务负责协议、缓冲区、
窗口和输入事件的转换。Wayland 池、buffer、surface commit 和 release 分别拥有明确
引用；应用退出、FD 关闭和窗口关闭不能释放仍在提交中的缓冲区。

## 窗口装饰与窗口角色

**窗口装饰、是否受桌面管理及窗口角色分别处理。** 应用自绘标题栏时保留 CSD，
由桌面绘制标题栏时使用 SSD；两种顶层窗口都需要独立原生窗口、焦点和 Dock。
无系统边框的 CSD 仍需正确处理边缘缩放、内容坐标和窗口状态，不能作为未受管理的
弹窗处理。当前原版 VS Code 已显示单套自绘标题栏，第 46 轮四核完成移动、物理
缩放、实际重新排版和自绘关闭的组合回归；Wayland SSD 协商与独立客户端仍待完成。

以下定义完整兼容契约；各项实现与验证状态见本节后文。2026-11-21 核对第 36 轮
`info-saved-marker.png`，VS Code 自绘标题栏外仍套有原生标题栏。当时产品适配器的
旧版 `present()` 为所有顶层窗口强制添加系统装饰；协议核心尚未提供
`zxdg_decoration_manager_v1`。已有画面只能证明窗口与内容显示，不能证明装饰正确。
VS Code 的 `window.titleBarStyle` 支持 `custom` 和 `native`；不能按程序名将其
永久视为某一种窗口，也不能通过改应用源码或删应用标题栏来通过验收。

| 窗口请求/角色 | 原生承载和装饰 | 必须保留的行为 |
| --- | --- | --- |
| 客户端装饰（CSD，包括 VS Code 自绘标题栏） | 独立的受管理原生顶层窗口；不重复绘制系统标题栏和边框 | Dock/任务切换、焦点、客户端标题栏拖动、边缘缩放、最小化/恢复、最大化/还原和关闭 |
| 协商的服务端装饰（SSD） | 同样受管理，由原生桌面绘制一套标题栏、边框与按钮 | 装饰尺寸不计入客户端内容尺寸，输入与绘图坐标一致，按钮动作回到对应客户端 |
| 弹出菜单、提示和子表面 | 按角色关联父窗口，使用相对坐标及正确堆叠 | 不额外生成顶层标题栏或 Dock 条目，正确处理焦点、grab 和父窗口销毁 |
| 全屏与最大化 | 独立窗口状态，遵循实际工作区和屏幕尺寸 | CSD/SSD 与全屏不混为一谈；退出状态后恢复几何，报告实际状态 |

Wayland 在未协商 SSD 时由客户端自行装饰。后续实现 `xdg-decoration` 时，应按每个
`xdg_toplevel` 记录请求和最终协商模式，并与 configure/ack/commit 对应；不能通过
截图、像素内容或进程白名单猜测是否需要标题栏。模式变化应保留窗口身份、Dock
条目和生命周期，更新内容坐标与尺寸，避免重建窗口造成焦点丢失。未实现的协议
和状态不能提前向客户端公布。

X11 的 XWM 需要分别处理窗口类型、装饰请求和状态：审查并遵守
`_MOTIF_WM_HINTS` 的装饰提示，结合 `WM_TRANSIENT_FOR`、`_NET_WM_WINDOW_TYPE`、
`_NET_WM_STATE`、`WM_NORMAL_HINTS` 及 `override_redirect` 的语义。装饰、父子关系、
是否受管理和是否出现在 Dock 中分别判断，不能用一个“无边框”标志替代所有角色。
这部分仍属于阶段 6，没有 X11 通过证据。

实现顺序与基线缺口：

1. 原生窗口管理与系统装饰解耦。现有 `XWIN_FRAME_OFF` 创建路径未注册 Dock，不能
   只切换该类型就宣称支持 CSD。统一内容几何在绘图、指针命中、缩放、最大化、
   任务切换和关闭中的使用；现有系统装饰偏移不能继续套到 CSD 内容上。
2. 补齐协议到原生桌面的窗口操作。检查时的核心未处理 `xdg_toplevel.move`、`resize`
   和 `set_minimized`，最大化/全屏只回报未改变的 normal configure。移动/缩放必须
   校验 seat、输入 serial 和操作归属，报告真实尺寸及状态，不能伪造操作成功。
3. 先验证 CSD 的完整管理链，再启用对应产品映射；SSD 协商也要有独立客户端验证。
   弹窗与子表面继续按其角色实现，不借用主窗口的无边框路径掩盖缺失功能。

验收同时覆盖原版 VS Code 的 `custom` 和 `native` 标题栏配置，以及独立 Wayland
客户端的 CSD/SSD 请求。每种模式都要实际检查标题栏数量、内容完整性、按键/点击
坐标、拖动、缩放、最小化/恢复、最大化/还原、关闭与 Dock/任务切换；两个窗口
可以使用不同模式。标题栏模式变更、缩放比例变化及弹窗销毁另有生命周期检查。
不把只有“无外框截图”而控制按钮失效的结果计为通过。

依据为 [VS Code 标题栏设置](https://code.visualstudio.com/docs/configure/custom-layout)、
[上游 xdg-decoration 协议](https://gitlab.freedesktop.org/wayland/wayland-protocols/-/blob/main/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml)
及 [xdg-shell 协议](https://gitlab.freedesktop.org/wayland/wayland-protocols/-/blob/main/stable/xdg-shell/xdg-shell.xml)。
只依据公开协议独立实现，不因支持装饰协商引入未经许可审查的窗口管理器实现。

2026-11-21 的实现增加 `XWIN_CLIENT_DECORATED` 和 `XAPI_WINDOW_CONTROL`（7510）。
CSD 仍是受管理的 `XWIN_NORMAL`，走同一 Dock 发布、焦点、任务切换和关闭路径；
客户端像素、绘图事务、指针命中、缩放与最大化按零系统装饰偏移处理。旧原生应用
继续使用原来的系统装饰，遗留 `FRAME_OFF` 语义保持不变。窗口控制仅解析已发布且
属于调用进程的句柄；协议层检查座席、按下 serial、表面归属和重放，原生层再次
检查仍在进行的左键手势。新增接口与服务、内核、模块必须配套；服务检测不到
CSD 能力时明确失败，避免静默退回双标题栏。

协议核心已接通 move、resize、minimize、maximize 和 restore；最大化及缩放状态
来自原生窗口的实际结果，拒绝操作时不伪报状态。缩放结束有清除 resizing 的
configure。宿主 ASan/UBSan 测试覆盖两种装饰的精确尺寸、内容保留、Dock 发布、
分配失败/代际变化回滚、调用进程所有权、错误/过期/重放 serial，以及已有绘图、
控件、鼠标、关闭、生命周期和桌面路径。另有产品适配器焦点测试，验证获得焦点时
同步真实修饰键，以及未匹配到按下的释放事件也能清除 Ctrl/Alt 状态，不生成伪按键。
合并运行的 13 项直接相关回归与完整 `ninja all` 通过；其他桌面测试先前单独通过。
记录位于 `out/vscode/diagnostics/csd-20261121/`，含修改前后源码快照及冻结产物清单。

第 37 轮 `native-20261121-37-csd-retry/` 使用冻结产物、4 核、8 GiB、软件显示和
未经修改的 VS Code，以新配置启动，已显示无外层重复标题栏的真实工作台。
点击客户端最大化按钮后，服务记录原生结果 `1280x657 state=3`，画面显示客户端
还原按钮。`csd-maximized.png` 与 `csd-native-input.jsonl` 保留画面和真实输入。
首次尝试因包装器预建了运行器要求不存在的证据目录而在启动 guest 前退出，
另记为 `PRE_GUEST_RUNNER_ERROR`，没有将其冒充来宾失败或通过。
后续 `csd-drag-continuous.png` 确认实际移动；客户端最小化后窗口隐藏、Dock 条目
保留，Alt+Tab 任务切换恢复后仍能显示原文件中英文。最初只发送一个大位移的
拖动尝试，以及在移动前等待拖动请求的尝试，均未证明移动；客户端在越过拖动
阈值后才发起 move，持续位移的测试才提供了实际移动证据。Dock 点击恢复没有
确认通过，不能用任务切换恢复替代该项验收。

第 37 轮物理边缘缩放未生效，源码核对发现扫描错误地按“有系统装饰”筛选，
排除了 CSD 受管理窗口；现已改为按普通受管理窗口筛选，并用真实鼠标手势函数
增加 CSD 右边缘按下/拖动回归。另发现焦点切换清空按键位图后，未匹配到按下的
释放事件会跳过修饰键同步；现改为在焦点进入和按键去重前同步真实状态。独立
适配器测试复现并验证该项行为，但尚不能认定它解释了本轮所有输入问题。

本轮 `xj380csd37` 保存尝试没有生效，退出后磁盘中的 `hello.txt` 仍是原来的 64 字节，
SHA-256 `49760886e77e763fb22e60c0297b6ed86db0ed86874ffb1af7219af04d44452d`。
自绘关闭按钮的尝试也没有正常结束应用；1300 秒诊断截止后由运行器停止 QEMU，
结果为 FAIL，`application_clean_exit=false, guest_poweroff=null`。磁盘已完整归档，
原版扩展报告通过，原版 code ELF 从磁盘读出的 SHA-256 仍为
`c9b5e01f7a13f7fcf11b378a8918856ba3e9aa27fc75d0cb85be695fdfa1c925`。
画面、输入记录、线程采样和 `csd-interaction-evidence.json` 已归档，不将超时结束
记为正常关闭，也不将有工作台画面记为保存或完整交互通过。

第二版冻结目录 `csd-20261121-v2/` 保留同一内核，修复物理边缘命中和产品修饰键
同步；模块 SHA-256 `24a747ecfeac7eec213e3cfca68ce15e6850b9ba356a05894f5de8d86f3e4306`，
服务 SHA-256 `5d99198558ae59fd3dd363b43dc1437e28a49feb9230e2464a36edb30b37644e`。
第 38 轮 `native-20261121-38-csd-input/` 复验了最大化/还原和连续拖动；右边缘
物理拖动后原生窗口缩小，随后 `csd-v2-resize-settled.png` 显示真实标题栏、编辑区
和侧栏已重新布局，不能只用第一帧旧内容被裁切的画面判定通过。Quick Open
准确收到 `hello.txt`，打开后可见原中英文；输入 `xj380csd38` 后先观察到未保存标记，
再保存，退出后的磁盘精确包含原内容和该标记，共 75 字节，SHA-256 为
`770550f9d04f47bcbfbe0866c3be1948ebd1a23a72a3d4f02274c039f7a376d3`。
原版扩展报告通过，code ELF 保持上述原始哈希，分区只读 `e2fsck -fn` 返回 0。

本轮最小化与任务切换恢复再次有效；Dock 点击恢复、自绘关闭按钮以及关闭快捷键
均未完成退出。最终协调器在观察期结束后终止应用并使 guest 正常关机，
`guest_poweroff=0, application_clean_exit=false, waited=0, wait_status=-1`；
不能将关机码 0 记为应用正常退出。读内存的 HMP 诊断未暂停/修改来宾，确认 Dock
两项禁用开关均为 0、已发布一项图标，指针 `(164,725)` 位于公布的图标矩形内；
后续需跟踪实际按下捕获、图标身份和恢复调用，不能归因于图标缺失或猜测全屏。
证据见 `csd-dock-state.json` 和 `csd-interaction-evidence.json`，本轮已停止并完整归档。
SSD 协商、客户端尺寸限制、完整隐式 grab、全屏、popup/subsurface、X11 和普通
桌面启动仍未完成；本节不是整体验收通过声明。本次没有引入第三方实现或新依赖。

第 39 轮 `native-20261121-39-csd-dock/` 在固定第二版产物中分段读取实际输入。
首次大位移期间，按住时来宾指针仍在 `(216,725)`，释放时才到 `(164,725)`；
不能只凭最终指针位置判断按下已命中图标。之后采用每次不超过 64 像素的相对
移动并读回坐标，确认图标内的按下捕获为 `active=1, type=Icon, dock_id=1`；
释放后捕获清空，原生焦点由空恢复到该窗口。原生鼠标处理与真实 Dock 捕获函数
也已合并到同一 sanitizer 测试，覆盖 CSD、匹配释放及拖到另一图标后取消。
该轮工作台仍为空白，恢复后的客户端标题栏未继续响应，故尚未将其计作完整的
可用窗口恢复或关闭通过。此前各轮失败记录保留，不能倒推全部属于输入时序。
观察期结束后协调器终止应用，guest 正常关机；结果仍为
`application_clean_exit=false, waited=0, wait_status=-1`，扩展未生成通过报告。
磁盘已归档，只读 fsck 返回 0，从磁盘读回的原版 code ELF 哈希不变。

另确认协议核心原先始终发送 `activated`，原生失焦和重新激活只发 keyboard
enter/leave，没有更新客户端装饰状态。现在按原生桌面激活策略发布对应窗口的
xdg_toplevel configure；状态切换保留实际最大化/缩放尺寸，重复焦点通知不生成
额外 configure，取消映射不再配置失效角色，重新映射清除旧尺寸和状态。
这是公开 xdg-shell 状态语义的独立实现，尚未证明其解释了上述运行现象。
新增测试在旧实现的“未激活初始窗口”断言失败，新实现通过两窗口切换、失焦、
恢复、尺寸保留及取消映射/重映射；14 项定向 sanitizer 回归和完整构建通过。
`csd-20261121-v3/` 保留失败基线、测试、源码和冻结产物；内核与图形模块仍是
第二版，仅服务改为 SHA-256
`72cdeb09d443bcd3706fd1c87e88ca794ee0cff72de6ed01d02b4dcef6a28c2b`。
第 40 轮 `native-20261121-40-csd-activation/` 约 186 秒显示单标题栏真实工作台。
最大化后通过文件树打开原文件，输入 `xj380csd40` 并保存；最小化时读回原生
位置 `(1290,24)` 和 `minimized=true`，Dock 按下/释放后恢复为 `(0,24)`、
`1280x657`，工作台和内容实际重新可见。恢复后输入 `xj380restore40`，保存后
再次点击客户端最小化按钮仍有效；Alt+Tab 恢复后，自绘关闭按钮移除窗口与
Dock 条目。协调器取得主进程 `waited=3, wait_status=0`，
`application_clean_exit=true, guest_poweroff=0`，没有由协调器终止应用。

关机后的文件精确为原中英文、第一标记、换行及第二标记，共 89 字节，SHA-256
`b989bc1f4cbd7528ec30e128c92871add995f8daa14e1fa40447f33d6c3204fe`；原版 code
ELF 哈希不变，只读 fsck 返回 0。画面、真实输入、几何状态及关机磁盘记录见
`csd-interaction-evidence.json` 与 `post-stop-verification.json`。这提供新服务的
单窗口恢复后继续操作与正常退出证据，尚未证明所有早先失败都由激活状态引起。

本轮 Quick Open 收到完整文件名后仍等待搜索结果，文件树最终打开正文；未将
搜索判为通过。扩展宿主 PID 18 的日志只有启动和正常退出，没有本地探针报告。
renderer 在 `03:12:53.941` 报告等待 ready 超过 60 秒，宿主日志到
`03:13:20.410` 才记录启动；后续需定位启动/握手延迟，不能以进程存在代替扩展
执行通过。新产物的同盘冷启动、双窗口及其余验收仍待完成。本次未新增链接依赖。

第 41/42 轮均从第 40 轮已关机磁盘复制启动，启动前镜像 SHA-256 相同，未重新
staging、重置配置或注入来宾文件。第 41 轮四核工作台持续空白；客户端最大化、
关闭及本轮新的退出记录有效，应用和 guest 均正常退出，但不计为 UI 持久化通过。
第 42 轮仅将 CPU 数改为 1，约 557 秒时画面显示原中英文及两条保存标记。
标题栏移动到 `(-168,112)`，物理右边缘缩放至 `1140x768` 后客户端实际重新排版；
随后自绘关闭未在 1200 秒截止前结束应用，最终由宿主停止 QEMU。其新退出记录
缺失，不能继承镜像中的旧成功记录。两轮关机磁盘的项目内容均未变化；第 42 轮
只读 fsck 返回 0。单核结果不替代四核验收，也不构成启动或关闭问题已修复的证据。

第四版服务只新增默认关闭、最多 1024 条的原生输入诊断，记录事件分发前后的焦点、
指针归属、交互 grab 和实际窗口状态；不声称修复功能。内核、图形模块与第三版
相同；9 项相关宿主回归、完整构建及启用诊断的协调器编译通过，冻结记录位于
`csd-20261121-v4/`。没有新增链接依赖。
后续另补两项生产输入路径的 sanitizer 回归：移动 grab 结束、真实释放、CSD 表面
坐标、窗口间指针切换及失败查询；物理边缘缩放不生成客户端点击，最终
`MSG_RESIZE` 在原生 resizing 状态解除后发送。两项均通过，记录在该目录的
`gesture-regression/`；它们不代替真实应用组合交互的验收。

第 43 轮 `native-20261121-43-csd-inputtrace/` 使用四核、8 GiB、新配置和第四版
服务，显示单标题栏工作台与原文件中英文。此次只测试标题栏移动，不包含物理
缩放：窗口实际移动到 `(-168,112)`、保持 `1280x768`。跟踪确认原生 moving
状态结束后清除 grab、恢复 pointer 归属，并向同一表面发送左键释放；随后在实际
关闭图标位置收到完整按下/释放。窗口及 Dock 条目消失，协调器取得
`waited=3, wait_status=0`，guest 正常关机。此结果排除了本次移动漏发释放的假设，
尚不能解释第 42 轮移动与缩放组合后的关闭失败。

本轮原版桌面扩展宿主 PID 17 实际激活 `xj380.native-acceptance-probe`，生成新的
`xj380-extension-result.json`，验证 `platform=linux, arch=x64, appHost=desktop`、
文件读回和编辑器打开。启动前运行器已删除旧报告，本轮扩展日志也记录实际激活；
退出日志为 code 0。原版 code ELF 的关机磁盘哈希不变，只读 fsck 返回 0。
诊断记录仍明确 `ordinary_desktop=false, vscode_acceptance=false`；四核冷启动、
缩放后的完整交互、SSD 协商和其余总体验收继续保留，不能以单次成功覆盖失败轮次。

第 44 轮内容持续空白；首次拖动未收到 move 请求，因此没有执行物理缩放。
客户端最大化、关闭有效，应用与 guest 均正常退出，原 ELF 与项目内容不变，fsck
返回 0。当前冻结内核另通过原有 proc FD 边枚举边关闭的四核两项回归，证据为
`csd-v4-proc-fd-close-4/`，没有复现此前的目录 cookie 缺陷。

重新启用私有 DevTools 管道前，新增输出负载回归复现诊断器累计读取 1 MiB 后
停止读取，令输出进程堵在满管道上。现保留总落盘日志 1 MiB 上限及每次 16 KiB
读取预算，但持续分批读取；超长帧标记也计入日志上限。旧夹具无法完成输出，
新 ASan/UBSan 夹具在超过上限的大量普通/超长帧后正常退出。另有最多八个初始
回复标记，仅表示收到回复，不代表命令成功，也不向串口复制页面内容。记录为
`csd-20261121-v4/pipe-drain-regression/`；此项仅修复可选诊断器。

第 45 轮浏览器确认原版版本、真实 workbench URL 和目标附着，
`waitingForDebugger=false`；最终只有查询 1–4 的回复，没有渲染侧 Runtime、
资源树和页面状态回复，也未导出完整启动跟踪。读取日志另使用 QEMU 时点源盘
备份，未切换原盘；该快照只代表已写出的磁盘状态，不能据文件缺失断言来宾内存
没有数据。窗口内容仍空白，后续真实鼠标坐标也未推进。采样抓到 Code 子进程
PID 10 持有全局用户内存锁，在 mmap 地址选择中扫描；真实请求为
`hint=0x1200000000, length=0x158fffff000, prot=0, flags=0x4022`。
最终协调器观察结束时 `waited=0, wait_status=-1`，guest 正常关机，但应用没有
正常退出；不能把关机码 0 计为关闭按钮通过。

生产地址选择夹具使用该 1.35 TiB 请求及 VMA 外的页表占用，复现旧算法超过
16 次冲突查询预算：它丢弃已找到的占用地址，逐个 4 KiB 候选重试。现保留原有
地址溢出、VMA 和 PTE 检查，直接跳到冲突页之后；重复冲突与上边界回归通过。
四项相关 sanitizer 回归和完整构建通过，证据及单独冻结内核位于
`mmap-search-20261121/`。合并修复后的原版应用结果单列于第 46 轮，未单独用
仅含 mmap 修复的内核运行原版应用。

另用原创 `tests/linux_fork_fpu.c` 验证独立的浮点继承缺陷。syscall 入口的用户
FXSAVE64 快照保存在入口栈上，而旧 fork 复制调度器 TCB 快照，旧 clone 在内核
准备后保存当前寄存器；两者都可能继承内核执行状态。相同 Linux ELF SHA-256
`1ebb7cc9c4f8b38d02ce2d3a0d3137fd3e065243128d7249a59e4c0e4f018f20`
在宿主通过，旧四核内核在 `child control words` 失败且正常关机。现在 fork 从
原入口快照复制，clone 在可抢占准备前保存私有用户快照并在发布前复制给新线程。
没有改变 PCB、TCB、PROCESSOR_INFO 或汇编布局。相同 ELF 的 fork 父/子进程和
clone 父/新线程四项，已在修复内核的单核、四核全部通过并正常关机；线程准备、
实际浮点入口回归及完整构建通过。证据为 `fork-fpu-20261121/`，包含映射与浮点
两项修复的内核 SHA-256 为
`a4f0357d7bfcdbb5b48d788dd057449ff40c5562ef510bbe1ac29b78ece34b5d`。
这两项缺陷分别有直接证据；不能仅凭独立探针宣称 VS Code 总体验收已经通过。
全部新增实现为原创代码，未导入第三方实现或新增链接依赖。

第 46 轮 `native-20261121-46-mmap-fpu/` 使用上述合并内核、四核、8 GiB 和干净配置，
保留第四版软件图形模块与 Wayland 服务。实际截图显示单套 VS Code 自绘标题栏和
真实工作台；窗口从 `(32,32)` 移至 `(-168,112)`，物理右边缘缩放后尺寸从
`1280x768` 变为 `1140x768`。随后截图确认内容和客户端按钮已重新排版；最终 resize
事件的原生状态为 2（CSD），resizing 已清除。直接点击缩放后的客户端关闭按钮
`(956,129)`，同一 surface 收到按下与释放，协调器取得
`waited=3, wait_status=0, application_clean_exit=true`，guest 正常关机。
这是新固定产物的一次移动、缩放和关闭组合通过，未覆盖或撤销第 42 轮失败记录。

关机磁盘只读 fsck 返回 0，原版 code ELF 哈希不变，原项目文件仍为 64 字节；本轮
没有测试编辑保存，也没有生成扩展通过报告。此次应用日志级别为 info，运行器明确
记录 `workbench_ready_marker_available=false`；`workbench_ready=false` 表示未取得
该 trace 日志标记，实际可见工作台由截图单独验证，不修改运行器结果来替代证据。
`csd-interaction-evidence.json`、`post-stop-verification.json`、原生几何、输入日志和
截图已归档。新内核四核冷启动、双窗口、终端和扩展重启的合并复验，以及 SSD、
普通桌面入口和其余验收项仍待完成。

第 47 轮关闭私有调试管道和启动跟踪，使用第 46 轮相同内核及软件图形路径。客户端
最大化有效，但约 456 秒的最后检查点仍为空白；宿主运行器以 143 退出，未观察到
应用正常退出，标记为 `INTERRUPTED_RUNNER`。实际采样的四个 CPU 均在空闲等待，
全局用户内存锁未占用，不能将这次现象继续归因于此前已经修复的 mmap 扫描。

第 48 轮从第 46 轮已关闭镜像做字节相同的四核冷启动，启动前两盘 SHA-256 均为
`61b819fe22b6037295ed636aa3040a90be0a7946dd64adff5bcb4e7581035e47`。
约 251 秒实际显示工作台，随后文件树显示 `hello.txt`；Ctrl+P 和文件名按键到达原生
服务，但没有显示 Quick Open 或文件正文。中断后运行器与 QEMU 均已消失，不能沿用
源盘旧的成功退出记录。归档为 `INTERRUPTED_RUNNER`，没有编辑保存通过项；只读
fsck 返回 0，原项目内容未变。两轮完整磁盘、输入、截图和恢复记录均保留。

另新增原创 `tests/linux_exec_fpu.c`，在 self-exec 前设置非默认浮点环境，在新映像
执行 C 之前保存状态。相同 ELF SHA-256
`0bb104d6e3ad185cff202f2d3a51ec95a3854c8dc0484daba03980a642484e57`
在宿主 Linux 通过，旧冻结内核四核在 `default x87 control word` 失败且正常关机。
[execve 的公开语义](https://man7.org/linux/man-pages/man2/execve.2.html)要求新程序恢复
默认浮点环境；当前实现原先直接从内核准备路径进入新映像，没有执行该重置。

现在仅在 Linux 新映像最终、IRQ 关闭的汇编交接处恢复初始 FXSAVE64 状态，恢复后
直接进入用户态。原生入口及 fork/clone 保存状态的独立返回路径保持原语义，不改变
PCB、TCB 或汇编结构布局。相同 exec ELF 的四项已在单核、四核通过并正常关机；
四核 fork/clone 的原四项也继续通过，实际浮点入口与线程准备回归及完整构建通过。
证据与源码前后快照为 `exec-fpu-20261121/`，新冻结内核 SHA-256 为
`3a9b81057eabfcc144b7de354d8c6e3cfd5e7d021a54e42e7935d618baee5b45`。
这证明独立 ABI 修复，尚不证明其解释了第 47/48 轮启动或输入现象；原版应用需继续
在新内核复验。没有导入第三方实现或增加链接依赖。

第 49 轮使用新内核，由临时 systemd 用户服务运行原版应用。最后检查点约 55 秒，
还未取得实际工作台验收结果。`qemu.log` 明确记录收到 systemd 用户管理器的
SIGTERM；用户 journal 同时记录整个用户会话关闭，状态为
`INTERRUPTED_HOST_SESSION`。恢复后只读 fsck 返回 0，项目未变，没有新的应用
正常退出记录。后台独立会话和临时用户服务都未解决宿主会话中断。

后续临时系统服务尝试因 sudo 需要交互认证而未启动；普通用户的限时 WSL 保持
进程也提前消失。第 50 轮再使用前台 PTY 连接启动同一新内核，最后检查点约
10 秒，尚未创建应用窗口；随后本线程 QEMU 与运行器句柄均已消失。恢复磁盘的
只读 fsck 返回 0，项目未变，状态为 `INTERRUPTED_RUNNER`。没有启用开机服务或
修改全局登录设置。继续长时桌面验收需要先保持 Ubuntu-22.04 会话稳定；不能把
这些宿主终止记录记为来宾正常退出、应用失败原因或通过证据。

用户随后确认，宿主 WSL 此前因内存泄漏崩溃，现已恢复。上述 journal 只记录终止
机制，不据此认定是用户主动关闭会话。恢复后核对宿主约有 10 GiB 可用内存、交换
使用为 0，未发现遗留 QEMU；第 51 轮继续使用同一冻结内核和软件图形路径，并将
宿主可用内存、交换和本线程 QEMU 的实际占用另存为 `host-resources.jsonl`。

第 51 轮 `native-20261121-51-restored/` 显示新内核下的单标题栏工作台，并从实际
文件树打开原中英文 `hello.txt`。初次截图没有显示输入结果，后续出现未保存标记；
关机后原版应用的 hot-exit 草稿精确为原 64 字节加 `xj380save51`，共 75 字节。
本轮未发送保存命令，项目文件仍为原内容，不能记为显式保存通过。客户端最大化
有效，自绘关闭后工作台曾提示等待较久，最终在约 869 秒取得主进程
`waited=3, wait_status=0`，guest 正常关机。宿主本轮持续存活，资源采样及退出后的
内存释放均有记录；这只证明本轮运行期间的资源情况。

本轮本地扩展宿主 PID 18 实际激活，新的报告验证了 Linux/x64、desktop、文件读回
和打开编辑器。只读 fsck 返回 0，原版 code ELF 哈希不变。关机磁盘、精确草稿、
扩展报告、截图、输入与资源采样分别见 `post-stop-verification.json` 和
`interaction-evidence.json`。扩展退出日志另有错误栈，不能据报告通过声称完整扩展
生命周期无误；新服务下的保存、终端、扩展重启及其他验收继续保留。

核对[上游键盘协议](https://wayland.freedesktop.org/docs/html/apa.html#protocol-spec-wl_keyboard-event-key)
发现产品输入适配器将修饰键变化置于对应 key 之前。协议要求由该 key 导致的
modifiers 变化在其后发送。新增生产函数夹具在旧实现的事件顺序断言失败，修复后
通过完整 Ctrl+P 按下/释放、重复键去重和失焦后的未匹配释放；三项定向 sanitizer
回归及完整构建通过。独立的顺序缺陷不等于已经证明它解释了本轮延迟输入。
`keyboard-order-20261121/` 保留失败日志、修改前后源码、测试和冻结产物；内核与
软件图形模块不变，新服务 SHA-256 为
`accc97db1e07b5246c13b12e7fa1736b740a1902a2c89e7d2e901639392d8272`。
第 52 轮使用第 51 轮正常关闭的真实配置与草稿继续验证。这是重用配置的新镜像，
没有重置配置，也不是字节相同镜像的冷启动验收。没有引入第三方实现或新依赖。

第 52 轮 `native-20261121-52-keyboard-order/` 实际恢复了 75 字节草稿，并用真实
Ctrl+S、Ctrl+End 和文字输入保存第二条标记 `xj380save52`。关机磁盘中的前 87 字节
与原中英文文件、两条标记精确相符。真实终端写入并读回 `t52` 的 `pty52\n`，
Ctrl+C 后 `int52` 为 `130\n`。客户端还原、标题栏拖动及物理边角缩放后，原生窗口
为 `1140×628`；工作台重新排版，真实 `stty size` 从 `8 49` 变为 `8 38`。

外部 shell 追加修改触发编辑器更新，但存在独立的输入差异：意图输入的
`printf '\next52\n' >> hello.txt`，在真实 shell 历史 `h52` 中变为
`printf '\ext52\n' >> hello.txt`。原生适配器日志有对应 `n` 的按下和释放，尚不能
确定后续哪个环节丢失该字符。最终文件为 93 字节，含实际 ESC 字节，未达到预期
94 字节；`post-stop-verification.json` 保留差异，验证脚本明确失败。不能以键盘
协议顺序修复、一次保存或文件监视更新概括为输入可靠性通过。

本轮扩展宿主 PID 18 未及时发出 ready，日志只有启动记录，没有新的验收报告；
实际扩展命令报未找到。错误对话框关闭后的原生主窗口焦点为空。后续恢复焦点时
误点登录按钮，测试文字进入未发送的聊天草稿，未执行扩展重启，不计为重启证据。
客户端关闭请求后未取得正常退出；运行器约 1800 秒超时终止来宾，
`waited=0, wait_status=-1, guest_poweroff=null`，最终结果为 FAIL。只读 fsck 为 0，
原版 code ELF 哈希不变。宿主持续存活，停止 QEMU 后可用内存约 9 GiB，不能把此轮
归因为 WSL 再次崩溃，也不能把磁盘可读算作应用正常退出。

针对独立的关闭焦点问题，生产 `delete_window` 旧实现会仅清空活动窗口。新增回归
在旧函数中复现失败；修复后按图层堆叠选择最上层可见的受管理普通窗口，兼容
CSD/SSD，排除隐藏窗口及未受管理窗口。关闭非活动窗口不抢焦点；图层锁内仅扫描
元数据，激活、Dock 和绘制在锁外。定向 sanitizer、窗口生命周期、关闭、桌面输入
和装饰回归及完整构建通过。`window-close-focus-20261121/` 保留修改前后源码和产物；
同一原生探针 SHA-256 `2484858e87effd90d093ea7b5cef80a1f64352f903f5476f0f3ea8a85f7ea5fa`
在四核来宾对照：旧模块关闭活动子窗口后无法将键盘送回主窗口；新模块通过两种
原生装饰组合。没有指针点击来恢复焦点，两次均正常关机、fsck 为 0，详见
`guest-matrix.json`。这不代替原版 VS Code，也不是 Wayland SSD 协商通过。

第 53 轮 `native-20261121-53-close-focus/` 使用同一已验内核、修复后的图形模块、
相同 Wayland 服务和干净配置，关闭私有调试管道。实际仍为空白启动页，最大化响应
正常；两次采样的 futex 截止时间向前推进，未捕获到正在执行的 fork 或持锁停顿。
约 790 秒点击自绘关闭按钮后，取得 `waited=3, wait_status=0`，guest 正常关机；
只读 fsck 为 0，原版 ELF 与 64 字节项目文件均未改变，没有扩展通过报告。
不能把正常退出或原生窗口存在计为工作台通过。第 54 轮保持这些冻结产物、内存和
干净配置，单独启用私有调试管道继续对照；它仍属于诊断运行，未取得总体验收。

第 54 轮 `native-20261121-54-close-focus-cdp/` 启用私有管道后仍为空白，浏览器查询
回应 id 1–4，但页面查询未返回。约 879 秒通过客户端关闭，应用与 guest 均退出 0，
只读 fsck 为 0，原版 ELF、64 字节项目均未改变，没有扩展报告。两轮都没有工作台
通过证据，也不能据此认定调试管道或图形模块就是根因。第 55 轮保持同一内核、
服务、内存及干净配置，改回早前显示过工作台的冻结软件模块做独立对照。

第 55 轮 `native-20261121-55-old-graphics-control/` 实际显示工作台，原版扩展
宿主 PID 17 生成并打开了有效 JSON 报告；它与第 53、54 轮的空白结果形成后续
对照线索，尚不能据此确定图形模块的因果关系。诊断文字最初误入扩展报告标签，
随后通过撤销和保存恢复了有效报告；项目文件仍为原始 64 字节，没有编辑保存通过项。
接着鼠标移动过程中，服务以 `invalid request or arguments` 拒绝请求并断开连接，
窗口消失；WSL 和 QEMU 当时仍存活。来宾未响应关机按钮，最终由宿主结束本线程
临时 QEMU，返回 -9，应用未正常退出，整体为 FAIL；只读 fsck 为 0。

为定位该拒绝，协议核心现在保留最后完整请求的接口、对象、操作码、长度及至多
四个数字参数；适配器先尝试非阻塞发送已排队的协议错误，再记录上下文和关闭。
原始失败原因不会被后续 feed 覆盖。生产协议与 transport 的两项 ASan/UBSan 回归
通过。共享工作区新增的 ISO9660 源码尚未进入其来源清单，主构建 preflight 因此拒绝；
没有修改或绕过这项校验。`wayland-request-error-20261121/` 是独立诊断产物：
使用规范构建图相同参数、快照后的原创 Wayland 源码与现有 XAPI 对象，不链接
ISO9660。它不能替代完整集成构建通过；第 56 轮将据此采集真实协议失败上下文。

第 56 轮 `native-20261121-56-request-error/` 在四核中重复指针路径未复现拒绝，
约 874 秒仍为空白工作台。原版自绘最大化与关闭正常响应，应用、guest 均退出 0，
只读 fsck 为 0；原版 ELF 与 64 字节项目文件未改变，没有扩展报告。原始 PPM、
backing、合成缓冲区和显存采样一致，未证明存在新的合成丢失。第 55 轮的工作台
和协议失败与本轮空白都保留，不能声称故障只发生于新图形模块。第 57 轮只将
CPU 改为一个进行对照，已显示工作台并打开真实含中文项目文件；交互与退出另验。

第 57 轮 `native-20261121-57-single-cpu/` 最终磁盘逐字节等于
`xj380waylandinput`（17 字节），SHA-256
`ecc955aa13b0682e466f350c4691979f0a7d0e400e5217015fc1b8dc06e745d2`。
这证明本轮实际文档编辑和保存；原版 ELF 哈希保持不变，只读 fsck 为 0。
文件树/编辑区焦点与画面有明显延迟，最终以真实全文选区确认编辑目标后替换内容。
关闭时原版报告 `veto.backups` 收尾迟缓，1800 秒宿主期限到达后结束 QEMU，
没有正常应用退出或 guest 关机证据，整体仍为 FAIL。保存等待采样捕获到主线程
等待 ext4 provider mutex、libuv worker 执行 SATA flush；单次采样未证明死锁或根因。
第 58 轮恢复四核、使用下述光标修复并关闭 Wayland/native-input 大量日志，继续
实际交互；它不是单因素因果试验，也不改变普通桌面与完整窗口验收要求。

第 58 轮 `native-20261121-58-cursor-release/` 已完成真实工作台编辑、保存、集成终端
和本地扩展的同轮验证。关机磁盘的 `hello.txt` 精确为 `xj380waylandinput`（17 字节，
哈希与第 57 轮上述值相同）；在真实 `sh` 提示符执行 `echo pty58 > t58; cat t58`，
画面显示输出及新提示符，磁盘 `t58` 精确为 `pty58\n`（6 字节）。执行 `exit` 后终端
关闭；本地扩展 PID 18 的报告通过读回与打开编辑器检查。客户端最大化及自绘关闭
按钮正常响应，协调器实际 wait 到应用退出码 0，guest 关机 0，只读 fsck 为 0。
原版 code ELF 哈希保持不变；`post-stop-verification.json`、原始截图和应用日志已归档。
关闭期间仍出现 `join.closeStorage` 迟缓，不能声称收尾性能问题已经解决。一次编辑器
选区采样在约 2.9 秒出现完整选区；不以立即截图的旧画面推断多分钟输入延迟。
此轮仍替换诊断 login、关闭沙箱/GPU，不作为普通登录桌面或完整兼容层通过声明。

针对仍出现的 shell 环境解析超时，新增原创的子进程阶段诊断，不改原版 Electron。
`child-process-fixed-4-20261121/` 保存相同脚本在宿主 Linux 和四核来宾的结果：
shell 输出、Node 输出、分离登录 shell 启动 Node 三项均收到 spawn、stdout、exit、
close，来宾分别约 0.529、3.961、4.416 秒；原版运行时哈希不变，guest 关机和只读
fsck 均为 0。这证明这些低负载路径能够完成，不证明图形启动负载下没有超时，
也没有用忽略错误或延长应用期限来替代定位。详细报告不记录继承环境的内容。

第 56 轮日志还暴露独立的光标缓冲区回收缺口：非顶层光标表面 commit 完成后
没有 `wl_buffer.release`，客户端无法据此复用或释放图像。现在已完成同步复制的
窗口缓冲区和本服务不再读取的 unmapped/cursor 缓冲区均在 commit 后释放一次；
保留的 metadata 引用不允许随后读取已释放图像。光标角色在 unmap 后保留，
set_cursor 校验对应 pointer resource 的 enter serial。仍使用原生指针，没有实现
客户端光标图像或隐藏，不能将此修复描述为完整光标支持或 WSL 泄漏根因。

`wayland-cursor-release-20261121/` 保存宿主旧核心失败、新核心 ASan/UBSan 通过，
以及相同独立 Linux ELF 的四核来宾对照。ELF SHA-256 为
`cebcc900432f27364de17f8935e93e604afb872f0ade7f09cfa286a43f87c129`：
旧服务真实 pointer.enter 后收到了 frame callback 但一直等不到 release；修复服务
连续回收 24 次图像，只生成一个原生顶层窗口。两种来宾正常关机、只读 fsck 为 0，
真实四象限像素均通过。最初基线在首帧发布前截图失败，未执行到协议检查，不作
回收缺陷证据；其原始结果仍在 `wayland-cursor-baseline-4/`。运行器现在保留有界
重试的原始截图，并以实际像素通过后才注入指针。新服务 SHA-256 为
`6192191da85c3a9fafbbfd454d67132570a50f6070dcaa39ff3936d473d7e3ec`，
属于上述独立构建范围，未新增第三方依赖。

随后对上述 metadata 所有权约束做独立检查，确认旧核心在没有新 attach 的 commit 中
仍从已 release 的客户端映射读取像素。现在每次新 attach 将有效像素行复制到服务
自己的存储；状态提交使用该副本，客户端行填充不作为像素保存，替换、unmap 与销毁
释放副本，另有每连接 256 MiB 的 retained-pixel 上限。未新增第三方实现或依赖。
`wayland-retained-pixels-20261121/` 记录旧核心的明确断言失败、新核心两项 ASan/UBSan
与真实 libwayland 回归通过，以及完整 `./ninja all -j2` 构建通过。

同一独立 Linux ELF SHA-256
`1fc3438a3d47070643ce9323519d1ec81fe393d9999af741cdafec7b7ba152ce`
在四核中先提交四象限图像，收到 release 后销毁协议 buffer/pool、改写共享内存为黑色，
再做五次仅几何提交。旧服务显示黑块；修复服务仍显示裁剪后的原图，四象限各约
14400 像素，并且出现最后几何提交产生的 6400 像素黑色边条，排除了首帧旧截图。
两种来宾均正常关机，只读 fsck 为 0。新服务 SHA-256 为
`b8bd18c00022daa332fa0c09f176dc08d88810b30689b7af142f039bbaa63c9f`。
此缺陷已经有独立复现和修复证据，尚未证明它就是 VS Code 历史空白窗口的根因。
最后仅调整借用指针的注释和折行，再次完整构建通过；当前服务哈希
`7fbdd9c11d306f407c5b32cc66a63a8c2d669990b281b26ba29067a0e2cbd80a`，
所有装载段的地址、大小及字节与上述已测试服务一致，见 `final-build-verification.json`。

第 59 轮 `native-20261121-59-cold-retained/` 从第 58 轮正常关机磁盘的独立副本
冷启动，只替换上述新服务并清除旧完成记录，保留原始配置和保存文件。采样画面
在约 2–10 分钟仍为空白；本轮没有可见重开工作台的证据，扩展报告也仍为旧记录。
客户端最大化与关闭正常响应，应用、guest 退出 0，只读 fsck 为 0；17 字节文档、
原版 ELF 和源磁盘哈希保持不变。`ui-observations.json` 明确不把文件仍在磁盘上
或正常关闭替代冷启动界面验收。修复释放后读像素并未消除本轮启动不稳定。

后续工作区的 ISO9660 来源清单校验已恢复通过，`./ninja all -j2` 完整集成构建
通过；日志与冻结产物保存在 `wayland-cursor-integration-20261121/`。
该组新内核、图形模块及服务尚未组合通过真实 VS Code 来宾验收，不能用构建结果
代替运行结果。第 58 轮仍使用其记录的独立冻结内核和软件图形模块，避免测试期间
随共享工作区变化而替换运行产物。

为区分输入链路，新增 `tests/linux_wayland_keyboard.c`：独立 freestanding Linux
wire 客户端实际接收并关闭 keymap FD，在真实原生窗口中检查四组
`abc\\next52\\n` 对应的按下/释放，再检查 Ctrl+P 的 key 与 modifiers 顺序。
`tests/run_wayland_qemu.py --keyboard-integrity` 在四核中发送 49 个物理输入步骤，
客户端精确收到 100 个按下/释放事件，其中有 8 次 `n` 按下；真实像素显示、客户端
退出、guest 关机和 fsck 均通过。产物为 `wayland-keyboard-wire-20261121/`，
Linux ELF SHA-256 `c321336d45775436a4aaf0f881d3e07e25ae01455e6fa72f0b8c9bd48575a250`。
这是低负载下原生输入到 Linux Wayland wire 的直接证据，未覆盖 XKB 文本转换、
Electron、PTY 或高负载输入；第 52 轮真实字符差异仍保留为未解决项。

## 实施顺序与退出条件

| 阶段 | 工作内容 | 退出条件 |
| --- | --- | --- |
| 1. Linux IPC | 完整 Unix 地址、SO_PEERCRED、SCM_RIGHTS、FD 退休和错误回滚 | 同一独立 Linux ELF 在宿主 Linux、1 核和 4 核 guest 中验证 |
| 2. 共享内存 | memfd、ftruncate、共享 mmap、seals、fork/exec/unmap 引用与 EOF 行为 | 跨进程可见、关闭 FD 后仍有效、私有映射隔离、截断/故障不破坏内核 |
| 3. 原生窗口服务 | Wayland 核心对象、wl_shm、xdg-shell、输出和 seat | 标准 Linux Wayland 客户端显示到独立原生窗口，能够输入、缩放和关闭 |
| 4. VS Code 运行时 | 锁定原版包、动态库闭包、Electron 多进程所需 syscall / procfs / IPC | 原版桌面 VS Code 在 Wayland 路径创建并持续更新真实窗口 |
| 5. 交互与桌面 | 键鼠、中文输入、剪贴板、文件打开、窗口归属与应用退出 | 完成下面的日常使用验收，桌面保持可交互 |
| 6. X11 | 审查并运行 rootless Xwayland，XWM 窗口关联和输入 | X11 路径下的 VS Code 与代表性 X11 应用通过相同窗口验收 |
| 7. 加速接口 | 与驱动工作流对齐格式、stride、导入句柄、同步和设备失效处理 | 软件路径保留；只有可验证能力才向客户端公布 |

截至 2026-11-20，阶段 1–2 的若干关键路径已有单核/四核 guest 证据；标准 Linux
`wl_shm` 客户端已经能显示为两个独立原生窗口并验证像素。原版 VS Code 已创建
原生窗口，显示完整工作台、菜单和资源管理器，并收到真实的原生键盘焦点和按键；
已完成真实键盘编辑、保存、正常关机及整盘副本冷启动重开，UTF-8 内容与文件哈希
已核对；集成终端已显示 shell 提示符、完成文件读写并响应 Ctrl+C，原生尺寸切换后
PTY 列数确实变化。原创本地扩展已在真实扩展宿主执行，重启后由新 PID 再次执行；
长时间响应性与普通桌面流程仍待验证。
seat 在独立 keymap FD 可用时公布键盘和指针能力。
阶段 3 的完整交互条件及阶段 4–6 尚未通过；Unix datagram 和 mmap EOF/截断撤销
也未完整实现。
VS Code 的 `--version`、CLI、
Server 或浏览器页面均不能代替阶段 4–6 的桌面应用验收。若临时需要
`--no-sandbox`，结果必须明确记录为诊断运行；不能据此宣称沙箱已实现。

Linux 运行库按实际 ELF 和动态加载需求收集，保留 soname、符号版本、包哈希、
来源和许可证。基础运行时、GTK/GLib、字体/XKB、NSS、音频和桌面服务分别确认。
找不到依赖时让检查失败，不把空实现或返回成功的 syscall 当作已经支持。

## 日常使用验收

- 从原生桌面启动原版 Linux VS Code；记录包、内核、服务和镜像哈希。
- 在两个独立原生顶层窗口打开工作区；移动、缩放、最小化、恢复、切换焦点并关闭。
- 分别使用自绘与系统标题栏，确认每个窗口只有所需的一套装饰；自绘标题栏按钮、
  拖动/缩放和 Dock/任务切换正常，弹窗不被误当成普通主窗口。
- 编辑 UTF-8 文件、保存、重启后重新打开并核对内容；外部修改触发文件监视。
- 中英文输入、组合键、滚动、选择，以及 VS Code 与原生应用之间双向复制粘贴。
- 集成终端运行实际 shell，核对 PTY 尺寸、信号、子进程退出和文件读写。
- 扩展宿主执行一个有可观察结果的本地扩展；重启扩展宿主后窗口继续可用。
- 连续创建/关闭窗口并退出应用，检查 FD、共享内存、进程和窗口回收；原生桌面和
  普通应用启动仍可用，serial 中没有 page fault、panic 或锁恢复异常。
- 分别记录 Wayland 和 X11 路径的结果。GPU 加速留到软件绘制路径验收之后。

## 许可边界

XJ380 产品维持闭源；OpenXJ380 的原创通用兼容代码遵循其 Apache-2.0 约定。
引入上游前必须按具体版本、文件、启用选项和传递依赖审查，不能从项目总许可证
推断所有文件可链接。GPL 实现不能链接到内核或闭源原生程序。

Wayland 协议、libwayland 和 Xwayland 是待审查的具体输入，不因本方案采用其协议
就自动获准导入任意源文件。保留原始版权和 notices；若使用 LGPL 动态用户态库，
分别满足该库的替换、源代码和分发要求，不把它们重新标为 Apache-2.0。
独立进程的分发也需要保留其自身许可证和义务。

`tools/vscode_graphics_runtime.lock.json` 只选择实际审查过的 DSO 与数据文件。
目前安装 94 个独立 Linux DSO，以及 evdev/pc105/us 所需的 53 个原始 XKB 数据文件。
PNG 图标识别使用原创 Apache-2.0 的最小 MIME magic/glob/types 数据，不导入完整的
shared-mime-info 数据库或新增解码插件。选中的 GdkPixbuf DSO 已内置 PNG 解码器，
仍保留它本身的 LGPL 条款；配置数据不会改变动态库的许可或发布范围。
不安装包内其余程序、可选插件或未选择的数据。xkeyboard-config 的 `symbols/ir`
含 GPL-v2 标记；`symbols/fr` 含关于外部 GPL 版本的来源注释，两者均未纳入此集合。
不能据此概括整个数据包或整个 `symbols/fr` 文件的许可。

选中的 `symbols/us` 保留 Programmer Dvorak 独立五条件许可及其公共领域段落，
并保留上游 COPYING 与独立许可原文；不把它简单标为标准 BSD-3-Clause 或 Apache-2.0。
本次只验证 US 布局，其余布局需要分别审查和测试。字体配置为原创配置，使用既有
`/system/resources/font/XJ380F.ttf` 和 `XJ380C.ttf`，没有引入新字体；Linux fontconfig
设置安装在 `/etc/fonts/fonts.conf`，缓存使用用户的 XDG 缓存目录。

Microsoft 官方 VS Code 二进制适用产品条款和随包第三方条款，与 MIT 的 Code - OSS
源码许可证有区别。锁文件目前限定 **本地兼容性验收**，
`release_image_inclusion=false`；没有加入发布镜像或对外分发流程。
扩展有各自条款，验收优先使用原创本地扩展。未把第三方实现复制到内核或原生应用。

参考资料（访问日期 2026-11-19）：

- [Wayland 核心协议](https://wayland.freedesktop.org/docs/html/apa.html)
- [xdg-shell 协议](https://gitlab.freedesktop.org/wayland/wayland-protocols/-/blob/main/stable/xdg-shell/xdg-shell.xml)
- [Linux memfd_create](https://man7.org/linux/man-pages/man2/memfd_create.2.html)
- [VS Code 产品条款](https://code.visualstudio.com/license)

## 最新证据：2026-11-20

`native-20261120-11/` 使用上述固定记录锁内核，启用原创本地扩展，但沿用恢复的
用户配置。原生窗口一直停在启动空白页；主进程日志完成 shell 环境解析后，网络服务
曾因 15 秒未建立连接退出并重启，尚未取得工作台 ready 或扩展报告。只读 CPU / 线程 / FD
采样保存在 `blocked-startup.json` 与 `user-wait-snapshot.json`：CPU 可进入 idle，
内存操作锁无持有者，已采集的 stream 队列为空，通信 FD 仍在 epoll 观察列表。
这些是排查线索，尚不能把停顿归因于某个缺失调用。该轮未出现之前的 GTK seat
断言，但也尚未进入可重现 SQLite agentHost 问题的阶段，不能据此声称其已修复。

拖动原生标题栏后点击关闭按钮，主进程日志记录 `Lifecycle#window.on('close')`，
协调器得到 `waited=3, wait_status=0`；guest 正常关机并完成 ext4 cleanup，磁盘已归档。
本轮 `application_clean_exit=true`，`workbench_ready=false`，编辑文件哈希没有变化，
`extension_probe_passed=false`，`vscode_acceptance=false`。正常关闭这一项不能替代
编辑、终端或扩展验收。

selection 焦点顺序修正已编入固定服务
`selection-focus-service-20261120.elf`，SHA-256 为
`7f7eed196ebde592981b8bc203871fa6c4ccfa2974235aa75f8adc98ce713272`。
服务的独立 libwayland / 传输 sanitizer 回归通过；构建和测试日志分别为
`selection-focus-build-20261120.log` 与 `selection-focus-host-20261120.log`。
诊断运行器新增 `--fresh-profile`，把旧 VS Code / shared-storage / 缓存配置保留在镜像根
之外后启动；`--chromium-trace` 仅开启原版 Chromium 的详细日志；`--wayland-service`
允许指定冻结服务，避免并行工作流的产物变化混入验收。运行器回归检查旧 profile 备份
不进入镜像、工程和扩展保留，以及旧保存标记不得算本轮编辑成功。
`native-20261120-12/` 使用相同固定内核、软件图形模块、干净 profile 和新固定服务。
原版主进程的 `SystemFontConfi` 线程在字体初始化时跳转到空地址，
`rip=0, rsi=0x706f7374`（`post` 字体表标签），随后以 `wait_status=35584` 异常退出。
尚未取得返回地址，不能据此确定是 FreeType、fontconfig 还是兼容层导致。
本轮没有创建原生窗口或进入工作台；guest 正常关机且磁盘归档完成，结果为 FAIL，
`application_clean_exit=false, vscode_acceptance=false`。干净配置可能暴露原缓存绕过的
字体扫描路径，后续以独立 Linux 字体探针和真实崩溃栈定位，不通过恢复缓存掩盖。

`native-20261120-13/` 在相同干净 profile 和四核配置下再次于字体线程发生异常，
`rip=0x400002ef5eb1, rdi=0`，主进程 `wait_status=35584`，没有原生窗口。
该轮未取得实际 VMA 和完整用户栈，不能仅按历史地址布局认定 FreeType 是根因。
guest 正常关机、磁盘归档完成，仍为 FAIL。

原创 `tests/linux_font_scan.c` 使用同一份 Linux ELF、已审查的 FreeType/fontconfig
DSO 和现有四份字体，在宿主 Linux、单核及四核 guest 均完成字体 face、PostScript 名称、
`post` 表、英文/中文字形渲染及非空 fontconfig 结果检查。
证据为 `font-scan-{1,4}-20261120/result.json`，ELF SHA-256 为
`ab88e77a35d85a47f53596cbd98649f1fe1e339f3ab3a2188c5e04c5ee5ad672`。
进一步通过原创 Node-API 探针在原版 code ELF 的 `ELECTRON_RUN_AS_NODE=1` 下执行
相同扫描，宿主和四核 guest 通过，见 `font-node-4-20261120/result.json`。
该测试覆盖 Electron 导出的分配器；宿主使用自己的匹配 loader/libc，其余选定 DSO
固定为测试 root。guest 使用完整已审查运行库。这些是局部扫描对照，未复现 GUI 的
间歇性故障，不能视为字体问题已修复或 VS Code 桌面验收通过。所有新增探针均为
Apache-2.0 原创代码，没有导入上游实现。

`native-20261120-{14,15}/` 的四核干净配置均创建了原生窗口，但停留在空白启动画面，
没有 workbench ready、编辑保存或扩展结果。CPU/线程/FD 快照中没有发现内存操作锁
持有者或已采集通信队列积压；主线程的定时 futex 截止时间持续变化，不能据此认定
一次 futex 永远不超时。两轮由协调器在观察结束后关机，`waited=0, wait_status=-1`，
因此 `application_clean_exit=false`。guest 正常关机、磁盘已归档，两轮均保持
`vscode_acceptance=false`，不把窗口创建或协调器结束进程计为通过。

`native-20261120-16/` 是相同固定产物的单核对照。原版在 666.257 秒报告 workbench
ready，但 `workbench-ready.png`、随后真实 Ctrl+P 输入后的 `quickopen.png` 仍为空白，
没有可见编辑界面、文件变化或扩展报告。观察超时后由宿主结束 QEMU，
`guest_poweroff=null, application_clean_exit=false`；磁盘已归档，最终结果为 FAIL。
不能以 ready 日志替代真实可见画面。该轮同时捕获 GPU 子进程的主动 SIGTRAP，
用户栈包含 `sandbox/linux/services/proc_util.cc:114` 的 ENOENT 检查；它与字体线程
异常不同，尚不能把这些故障归结为同一原因。

针对描述符检查新增了独立 Linux 枚举回归：创建 epoll/inotify/eventfd、打开 `/proc`
并相对打开 `self/fd/`，逐个对照 F_GETFD、fstat、fstatat、statx，再检查关闭、复用及
fork 后的表。宿主通过，旧固定内核在没有并发关闭时重复枚举 `0`；生产 getdents64 /
VFS / procfs 的 ASan/UBSan 测试同样复现。目录打开回调早于新描述符安装，第一次读取
若不刷新，后续 stat 才会插入遗漏的描述符，使缓存列表与读取游标错位。
现在 getdents/getdents64 在读取前刷新动态目录，刷新位于目录 spin lock 外；
10 项生产路径 sanitizer 测试及完整 `ninja all` 通过。guest 对照和原版应用结果将
分别记录，不能据此宣称 Chromium 中止或空白窗口已修复。
扩充后的同一 Linux ELF（SHA-256
`b31016bc6a58599b72169e060480da2545ebbbc95d84ace7baf3bcdb0921db82`）已在宿主、
单核及四核完成全部 23 项回归，两轮 guest 正常关机，见
`procfd-enumeration-ipc-{1,4}-20261120-2/result.json`。
固定内核 SHA-256 为 `f64a26f2e1a958021e4b8717d99e72ddb50ce6669b86a3d5855f1259c62dacb1`。
首轮宿主 DrvFS 活动串口文件读取报 ENODATA，失败证据保留在不带 `-2` 的目录；
运行器改在 Linux 临时文件系统运行活动镜像/日志，guest 退出后归档已关闭日志。
冻结软件图形模块不变。`native-20261120-17/` 的四核干净配置诊断始终停留在空白
启动画面，没有 workbench ready、文件变化或扩展报告。约 20 分钟后，真实鼠标拖动
原生标题栏并点击关闭按钮，main.log 记录了窗口 close、closed 和 shutdown；协调器
取得 `waited=3, wait_status=0`，随后 guest 正常关机，磁盘完整归档。因此该轮
`application_clean_exit=true`，但仍为 `DIAGNOSTIC_WINDOW, vscode_acceptance=false`。
没有向该轮发送 HMP quit；正常退出不能代替工作台可用性验收。
参考：[Chromium 描述符检查的原始实现](https://raw.githubusercontent.com/chromium/chromium/150.0.7871.0/sandbox/linux/services/proc_util.cc)。

新增的第 24 项映射可见性探针已复现独立的跨核缺陷。同一 Linux ELF
（SHA-256 `30f96f12c2c3a4838b4888c778ffe7a66dd49ea7d3652ad77e2609cf26155d7b`）
在宿主和旧冻结内核的单核 guest 通过；四核 guest 在 MAP_FIXED 返回后，另一 CPU
上的线程仍读取旧页。探针通过独立别名固定两个物理页，全程避免在拆除/重建间隙读取
目标页，控制页使用 acquire/release，不能以旧物理页被复用解释通过或失败。
基线见 `mapping-visibility-ipc-{1,4}-20261120/`，四核报告
`UNIX_MESSAGE_MAPPING_STALE remote_cpu`，此前 23 项全部通过。

现以原创 Apache-2.0 的 per-CPU 请求和确认协议实现用户页跨核 TLB 失效，
使用独立 IDT 向量 0xf1；解除映射在确认完成后才释放旧 frame，权限改变和直接替换
也走该路径。并发发起者在等待中处理彼此请求，handler 不分配、不取锁、不调度。
新页表先清零再发布父项；不改变 PROCESSOR_INFO 布局，也不扩展内核/MMIO 映射策略。
生产协议的 sanitizer 测试覆盖延迟确认、同时关闭 IRQ 的多个发起者、请求重用和
中断状态恢复；既有页表/稀疏范围回归及完整 `ninja all` 通过。
首次构建暴露 packed PTE 的原子 builtin 链接到未提供的 libatomic，已改用 x86
对齐存储及编译器发布屏障；失败日志保留，未增加第三方依赖。

新冻结内核为 `tlb-shootdown-kernel-20261120.krl`，SHA-256
`51004c24d02af30a983aaf81aef907c9adda977cc9d50ce0e6b41e951a94f562`。
`mapping-visibility-fixed-ipc-{1,4}-20261120/result.json` 均通过 24 项并正常关机，
四核明确记录 `mapping_remote_cpu_observed=true`。此证据证明已复现映射问题的修复，
尚不证明 VS Code 空白窗口或间歇字体异常已解决。

`native-20261120-18/` 固定上述新内核、相同服务和软件图形模块，以四核、6144 MiB、
干净配置和启用扩展启动原版应用，仍只显示空白原生窗口。最后运行器检查点为
276.427 秒；运行器返回 143 后 QEMU 曾继续存在，随后也消失，其最终退出状态和
原因未被观察到。停止后的活动镜像、串口和用户目录已恢复归档，状态改为
`INTERRUPTED_RUNNER`，`guest_poweroff=null, application_clean_exit=false`；未生成
`diagnostic.done`，项目内容未变化，也没有扩展结果。恢复的日志没有 renderer 日志
目录或 workbench ready，不得把旧 RUNNING 检查点、磁盘恢复完成或未捕获同步异常
当作应用通过。第 19 轮尝试在同一冻结产物上开启原版 Chromium 诊断日志，
但 QEMU 在绑定宿主调试 socket 时失败，serial 为空；这不是来宾启动失败的证据。
该轮旧结果字段 `guest_poweroff=1` 实际记录宿主 QEMU 的退出码，不能解释为来宾关机。
另一次重试的目录位于旧 Linux 宿主 `/tmp/xj380-vscode-native-20261120-19-2`。
后续通过权限外的只读检查恢复了 WSL 访问；重试的 serial 末尾有协调器结束、S5
准备和 ext4 cleanup，但运行器检查点仍停在 50.139 秒，没有最终退出码。此后 WSL
重启清空了 tmpfs `/tmp`，该轮最终文件和日志未完整归档，不能补推应用验收通过。
新的运行目录放在 Linux 用户目录中，并从第 18 轮已归档分区恢复独立 staging 根目录。

新增 `tests/linux_nested_epoll.c` 为独立 freestanding Linux x86-64 探针，覆盖空内层、
eventfd 就绪向外层传递、内层事件保留、drain 后撤销、poll(epoll FD) 和循环拒绝。
它不使用原生 API，也不修改 VS Code。可在 Linux 编译后将同一 ELF 用于宿主与来宾：

```sh
clang --target=x86_64-linux-gnu -fuse-ld=lld -nostdlib -ffreestanding -fno-builtin \
  -fno-stack-protector -fno-pie -no-pie -mno-red-zone -O2 -Wall -Wextra -Werror \
  -Wl,-e,_start -Wl,--build-id=none tests/linux_nested_epoll.c -o linux_nested_epoll.elf
python3 -c "from pathlib import Path; p=Path('linux_nested_epoll.elf'); b=bytearray(p.read_bytes()); b[7]=3; p.write_bytes(b)"
./linux_nested_epoll.elf
```

`tests/run_unix_message_qemu.py --nested-epoll --cpus 1` 和 `--cpus 4` 已接入该独立
探针：先执行 Linux 宿主基准，再把同一 ELF 放进临时来宾镜像，要求来宾报告与
宿主一致且正常关机。该选项不改变默认 24 项 IPC 回归，也不覆盖 VS Code 桌面验收。
真实 Linux 基准通过，旧冻结内核的四核来宾在 `empty inner is not ready` 失败；
证据为 `nested-epoll-baseline-4-20261120/`。匿名 epoll 原先使用 fsid 0，两个等待
入口均未检查其 watches，落入不适用的通用空回调路径。

现在 poll 和 epoll 等待共同检查嵌套实例的实际就绪状态；观察就绪不消费内层事件。
短持锁区仅捕获快照和增加原子引用，回调、分配和回收在 watch spin lock 外进行。
控制操作串行检查图循环，递归读取另有深度与祖先防护。观察项按注册时的 FD 编号
和打开文件对象身份匹配；关闭一个副本后仍观察原对象，编号复用不会转向新文件，
最后副本关闭后不再从该对象报告就绪。观察引用不阻止文件、socket 或 epoll 的正常
关闭；调用回调时另取可由任务退出路径回收的短期 operation pin。

增强探针还覆盖 FD 复制、关闭、编号复用、不同打开对象的 ADD/DEL 匹配。相同 ELF
SHA-256 `9263a2a516c247a07366a7451d19c2160101a762ba2e987bbfd371f644969fbb`
在宿主 Linux、单核与四核来宾通过，两种来宾正常关机；归档为
`nested-epoll-fixed-{1,4}-20261120/`。生产 epoll、poll 等待和 FD 生命周期的
ASan/UBSan 回归通过，包括并发相互添加循环；完整构建通过，日志为
`nested-epoll-build-20261120.log`。固定内核 `nested-epoll-kernel-20261120.krl`
SHA-256 为 `fc3f654edca54f38ca63b478f19225063e9b095666bb818cf573f0f1ceeb5576`。
这尚未证明 VS Code 停顿根因。尚未补齐 EPOLLET、
EPOLLONESHOT、Linux 的完整嵌套深度限制及关闭后的观察项即时摘除，不能将本次
就绪与身份修复表述为完整 epoll 实现。

第 20 轮使用上述固定内核、相同 Wayland 服务与软件图形模块，启用扩展并使用
干净配置；约 12 分钟仍为空白窗口，原生标题栏拖动正常。点击原生关闭按钮后，
应用 wait status 为 0，guest 正常关机；没有工作台、文件变化或扩展结果。第 21 轮
仅禁用扩展，观察至 547.727 秒仍无工作台；guest 正常关机，但协调器结束时应用
尚未自行退出。两轮均不能通过桌面验收，也没有证据把空白归因于扩展。
日志、画面和退出记录归档为 `native-20261120-{20,21}/`，完整磁盘位置记录在各自
`archive-location.json` 中。

第 22 轮加入可选的私有 DevTools 管道，暴露诊断启动器自身的 FD 传递错误：
原生 `SpawnInherited` 继承身份和环境，不继承打开文件，Electron 的 FD 3/4 因而
没有收到管道。该轮出现 ICU 数据初始化错误，运行器和 QEMU 随后消失，最终退出
原因未观察到；已恢复磁盘与日志并标记 `INTERRUPTED_RUNNER`，不推断正常退出。
现在仅在该可选诊断路径使用 fork/exec 传递 FD；内核和原生启动 API 未因此修改。
宿主夹具执行同一启动 helper，验证跨 exec 的 FD 所有权与有界消息分片处理，
ASan/UBSan 及诊断器编译通过。没有修改原版应用或引入新链接依赖。
第 23 轮来宾采样已确认 FD 3/4 为管道，且协调器持有正确父端。最终 DevTools
消息确认浏览器版本、真实 `workbench.html` 页面目标和调试会话建立，但 Runtime
启用、Page 资源树和只读页面状态查询均未得到渲染侧回复；画面仍为空白。原生移动
与关闭后应用 wait status 为 0，guest 正常关机；没有项目变化或工作台 ready。
完整日志和采样已归档为 `native-20261120-23/`。这项诊断修正不是此前空白窗口
问题已经修复的证据，下一步检查渲染初始化和进程通信的实际事件。

第 24 轮额外启用原版 Chromium 的 120 秒启动记录，文件为
`native-20261120-24/vscodeprobe/startup-trace.json`，包含 17,312 条事件。渲染器持续
处理定时任务、Mojo 消息和回复；浏览器收到了真实 workbench URL 的响应，而已记录
的渲染器文档初始化对应初始空文档，尚无 workbench 文档提交。采样覆盖浏览器、GPU、
渲染器和网络进程的 662 个页映射，各共享区域最多前八页，发现跨进程物理页别名；
这不是所有共享页或消息语义都正确的证明。下一轮补充独立的 `navigation` 事件类别，
定位响应处理到提交之间的状态。原生关闭后应用退出码与 guest 关机码均为 0，
项目未变化，工作台仍未通过验收。本轮没有修改内核或加入第三方实现。

第 25 轮加入 `navigation` 类别，观察结束后由协调器结束应用并正常关机；应用未自行
退出，仍无工作台。该轮没有导出完整启动事件文件，不能据命令行选项推断记录已成功。

进一步检查 Chromium 的子进程 FD 清理路径，发现它边读取 `/proc/self/fd` 边关闭返回
的 FD。原实现每次刷新目录后按当前条目的累积字节数跳过旧游标；删除前面的条目会
令后面的条目移到游标之前，导致漏关。生产代码夹具复现仅关闭 96 个中的 55 个，
独立 Linux ELF 在宿主通过，旧冻结内核的四核 guest 报告
`descriptor survived close-as-you-enumerate`。旧 guest 正常关机，失败证据为
`proc-fd-close-baseline-4-20261120/`。这项缺陷独立成立，是否解释应用空白需单独验证。

现在仅对 procfs 的 FD/TID 数字目录生成值快照并按编号排序，使用稳定的续读 cookie。
删除已返回条目或复用游标之前的编号，不再改变后续位置。分配、排序、用户复制和
回收在目录 spin lock 外执行，不把 child vnode 带出锁；并发增长超出快照容量会
有界重试。普通目录保留原路径，既有结构体和 syscall 编号未改变。
生产 procfs/VFS/FD 的 11 项 ASan/UBSan 测试通过，包括小缓冲区分批关闭、编号复用、
重置游标、短缓冲区和复制故障不前进游标；普通文件 I/O 作用域和 VFS 回归也通过。

`tests/linux_proc_fd_close.c` 的同一 Linux ELF（SHA-256
`6d9f218c766bbd23f2f18a63516f23cd9c5f09d000092173abd13fc16e61b001`）
已在 Linux 宿主、XJ380 单核和四核通过 512/64 字节缓冲区的两项回归，guest 均正常
关机；`proc-fd-close-fixed-{1,4}-20261120/` 保存证据，原有四核 24 项 IPC 回归也通过。
隔离构建冻结了原链接输入，重建对照内核的 SHA-256 与旧冻结内核完全一致；新内核
只重编 procfs 和 sys.cpp 两个对象，SHA-256 为
`a0003138bcc8de46f968a4892adc5e43f6aa6d7526f61f79fd99a65260d9b7bd`。
输入清单、构建命令及产物在 `proc-fd-close-build-20261120/`；集成 `ninja all` 也通过，
日志为 `proc-fd-close-full-build-20261120.log`。第 26 轮使用该隔离内核、原服务和原
软件图形模块验证未经修改的 VS Code。新增实现为原创代码，未导入上游实现或增加
链接依赖。参考 Chromium 的
[FD 清理流程](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/base/process/launch_posix.cc)。

第 26 轮已经实际显示完整工作台，并通过原生键盘打开含中英文的 `hello.txt`。
随后运行器退出码为 143，最终原因未观察到；恢复磁盘后文件仍为原内容，已标记为
`INTERRUPTED_RUNNER`，不计编辑保存。宿主 `/tmp` 另有容量耗尽，未证明与中断存在
因果关系。第 27 轮因验证器预先创建输出目录而在启动前失败，没有启动来宾。

第 28 轮使用相同隔离内核、软件图形模块和 Wayland 服务，工作台在 149.585 秒就绪。
人工核对 `workbench-current.png`、`hello-open-confirm.png`、`edit-saved-visible.png`：
通过原生 Ctrl+P 打开文件，Ctrl+End 后输入 `xj380save28`，Ctrl+S 保存，原有 UTF-8
中英文内容保留。原生标题栏移动及关闭有效；应用 wait status 为 0，guest 关机码为 0。
关机磁盘导出的 `hello.txt` 精确为原有两行及追加的标记，无末尾换行；SHA-256 为
`f00ac5d61e72fec2496d3db879bf38fa91b79c3d25f2741511e76a21e5f825c4`。
证据归档为 `native-20261121-28/`，独立人工记录为 `interaction-evidence.json`。
自动脚本的 `saved_input_marker=false` 只表示没有匹配它预定的另一串标记，不覆盖这项
人工核对和精确字节证据。本轮仍禁用扩展、GPU 和沙箱，使用测试 login，未通过完整验收。

`tests/run_vscode_cold_boot.py` 直接复制已正常关机的完整镜像，核对启动前 SHA-256
与源镜像一致，不重新 staging、重置 profile 或注入 guest 文件。第 29 轮使用第 28 轮
磁盘的完整副本，启动前整盘 SHA-256 为
`35ba993808d79c88c9090b75b7b5eb4ed1657cb34a8bc7e500be40d4381ee386`。
159.129 秒工作台就绪，`cold-file-reopened.png` 实际显示中英文和 `xj380save28`。
新建集成终端中的 `sh-5.3` 通过 builtin 写入并读回 `t29`，资源管理器显示新增文件；
阻塞 `read` 被 Ctrl+C 中断，原生最大化/恢复后 `$COLUMNS $LINES` 从 `47 8` 变为
`49 8`。shell 自行退出后窗口继续可用，随后正常关闭 VS Code，guest 关机码为 0。
关机镜像的 `hello.txt` 哈希保持不变，`t29` 精确为 `pty29\n`，源镜像也没有变化。
证据为 `native-20261121-29-cold/` 的 `cold-reopen-evidence.json`、
`terminal-evidence.json`、截图和最终磁盘记录。

串口在退出时报告丢记录，末尾完成标记未落盘，验证器第一次因此判为 FAIL。现在要求
镜像内退出文件的 ext4 mtime 和 ctime 均晚于启动前，且 waited 必须等于实际 child、
wait status 为 0；旧文件、仅改变一项时间戳、未等待/等待其他 child 和非零退出均被
宿主回归拒绝。第 29 轮的新写入退出记录满足这些条件，应用退出码确认是 0；
保留了 `initial_validation_error` 和 `exit-evidence.json`，未删除原始串口证据。

下一轮启用原创本地扩展，不启用私有 DevTools 管道。该 fixture 只读写它自己的验收
文件，不加载或执行工作区代码，现按
[VS Code Workspace Trust 声明](https://code.visualstudio.com/api/extension-guides/workspace-trust)
标注支持 Restricted Mode；没有关闭原版工作区信任机制。扩展宿主是否真正执行仍需
以实际报告和界面结果验证。

第 30 轮移除私有 DevTools 管道并启用扩展，168.591 秒显示工作台，但 fixture 仅有
目录而未登记到已有的空 `extensions.json`。它没有执行；后期画面变黑，普通关闭未
完成，协调器最终结束应用，guest 正常关机。`native-20261121-30-extensions/` 保留
失败现场，不能把这些现象都归因于登记缺失。日志还记录 Agent Host 多次因
`SQLITE_IOERR_SHMMAP` 退出，以及扩展宿主一度不响应。

测试 staging 现只更新自身 fixture 的原版扩展 profile 登记，保留其他扩展条目。
四项运行器回归通过；同一原版 VS Code 的宿主扫描器在隔离目录正确列出
`xj380.native-acceptance-probe@0.0.1`，证据为 `extension-index-host-oracle-20261121/`。
此项是准备步骤核验，不计来宾扩展宿主验收。格式同时对照了随包 `out/mainImpl.js`
及上游的 [profile 扫描定义](https://github.com/microsoft/vscode/blob/main/src/vs/platform/extensionManagement/common/extensionsProfileScannerService.ts)；
没有修改应用实现或复制该扫描器代码。

第 31 轮在同一隔离内核、服务和软件图形模块下，162.365 秒进入工作台；没有启用
私有 DevTools 管道。原创本地扩展自动写入并读回自己的 JSON，打开报告编辑器，
首次真实扩展宿主 PID 为 17。通过已目视确认的原版 `Developer: Restart Extension Host`
命令重启后，新 PID 25 再次执行，报告时间前进，`readbackVerified` 与 `editorOpened`
均为 true；随后原生键盘仍能打开含中英文的 `hello.txt`。原生移动、关闭有效，应用
wait status 和 guest 关机码均为 0，磁盘最终报告与截图一致。证据为
`native-20261121-31-registered/` 的 `extension-restart-evidence.json`、原版日志和
`extension-first-result.png`、`extension-restart-settled.png`、`file-after-extension-restart.png`。
这证明本地扩展执行和重启，不代表所有扩展、Agent Host、沙箱或普通桌面流程已通过。

针对 ext4 拒绝可写共享映射的独立限制，新增原创 Linux ELF
`tests/linux_file_shared.c`。初版六项在 Linux 通过，旧应用内核的四核来宾在首次
可写共享 mmap 返回 `-95`，来宾正常关机，证据为 `file-shared-baseline-4-20261121/`。
增强版另覆盖原 FD 被替换后不可提升权限、可写映射关闭并复用 FD 后仍可恢复原权限、
真实 VMA 分割及 msync 参数检查，共八项。相同 ELF SHA-256
`a0b15be25161ff102a9e9d3ac324434f9377cf896fa6301126c7efc9d6c3ff36`
在 Linux、修复后的单核和四核来宾通过，两种来宾均正常关机。关机后另从磁盘提取
完整 8192 字节，核对 `ACE`、第二页 `D` 和所有零填充；SHA-256 均为
`ab8bc14f0446e9891bfd2b4dbcd68660dd117b6d0f03f61e922f8e66bdcd6b04`，
`e2fsck -fn` 均返回 0。证据为 `file-shared-fixed-{1,4}-20261121-v2/`。

对照内核先冻结 239 个链接输入，重链接与完整构建逐字节一致，SHA-256 为
`5901465301ea52559f1c7503e52f34d4e1dd6ee019f84b31607f88eb9ada2ecc`；
增强版探针在该四核对照仍返回 `-95`。修复仅替换 ext4、通用 syscall 实现和产品
syscall 派发器三个对象，固定内核为 `shared-file-build-20261121/fixed.krl`，SHA-256
`de1e1b66b42ebf040c1ff7337e4e28885997ed5f10617a02a6120855dcb9ac8b`。
完整构建及生产 mmap/mprotect/msync、共享帧、ext4 缓存和文件 IRQ scope 的
ASan/UBSan 回归通过，构建日志为 `shared-file-full-build-20261121.log`。

普通 ext4 文件现在可在现有 EOF 范围内建立共享可写页，read/pwrite、独立打开别名
和 fork 使用同一缓存帧；关闭所有 FD 后仍可 `msync(MS_SYNC)`。fsync 和全局 sync
先写回相关缓存。映射权限在 mmap 时捕获，后续 mprotect 不查询可复用的原 FD。
写回临时引用与缓存节点引用分别保活，I/O 错误保留缓存并返回错误，避免悄悄丢失数据。
这次没有新增外部实现或链接依赖；ext4 第一方 Apache-2.0 来源清单检查通过。

限制仍包括共享文件的 PROT_NONE 恢复、整页越 EOF 映射、需要撤销现有 PTE 的截断
以及异步/失效同步协议。当前只支持 `MS_SYNC`，其他合法模式显式返回
`EOPNOTSUPP`，未知标志或同时指定同步/异步返回 `EINVAL`，不应表述为完整 Linux mmap。
第 33 轮使用该内核、原固定 Wayland 服务和当时构建的图形模块，以四核、6144 MiB、
启用扩展和关闭 shader cache 的相同诊断配置重跑原版 VS Code。137.915 秒报告
首工作台 ready，后续画面确认中英文文件；保存后的最终磁盘内容严格等于原文件加
`xj380save33`，SHA-256 为 `94391170f9b33db8084c76c2ad58a5ed9cf7aa51dd3ba51e3fc689490b40c8f1`。
本地扩展在 PID 17 执行并验证自己的读回，未修改原版程序；最终日志没有此前的
`SQLITE_IOERR_SHMMAP`，但这不等于 Agent Host 或在线功能已验收。

本轮初始化和文件打开明显迟缓。两次采样中 ext4 写事务、文件系统锁及 VM 锁等待
发生推进，不能据单次等待栈断言死锁。通过原版 Ctrl+Shift+N 创建第二个顶层窗口，
两者均显示真实工作台；第二原生标题栏拖动有效。一次原生控制按钮尝试改变了几何，
没有证明最小化/恢复。约 779 秒时，串口记录连续物理分配失败，随后主进程和两个
子进程在 not-present 页上故障；应用 wait status 为 35584（退出值 139），guest
正常关机。因此该轮最终为 FAIL，不能把保存、扩展或双外框出现计作整体通过。
证据为 `native-20261121-33-shared-file/` 的 `interaction-evidence.json`、
`memory-failure-evidence.json`、最终文件、日志及 `two-native-frames.png`。

第 33、34 轮结果记录的图形模块 SHA-256 实际为
`fd7617f2ba6cbef2e2ef70ccd2a93cd0c983456e0600e3128305bf4eb84f0264`，
运行器未显式指定覆盖项，因而复制了当前 `out/graphics.sys`；不能称为第 31 轮的
原固定模块，也不能与第 31 轮作单内核变量比较。现已从第 31 轮关闭的磁盘恢复
SHA-256 `12aa41fc172baded12f8dce06071457b1362323d1618347b7601dd2935269cad`
到 `shared-file-build-20261121/graphics-baseline.sys`，后续必须显式指定。
该差异不影响共享映射原始探针的对照；那些来宾均使用原固定模块。

第 34 轮仅将内存改为 8192 MiB 做诊断对照，其他产物和启动选项与第 33 轮相同；
151.750 秒报告首工作台 ready，后续第二个原版工作台也实际显示。第二窗口关闭后，
首窗口重新可见；最终按最新坐标点击原生关闭按钮，应用与 guest 均以 0 退出。
先前按旧坐标的一次点击实际命中最大化，已保留操作和画面，不能算作关闭失败。
该轮约 1155 秒内未记录物理分配失败或用户缺页，但路径输入出现重复字符，且最终
本地扩展报告未通过；不能作为完整交互验收。

只读 buddy 采样在首窗口阶段有约 4092 MiB 空闲，双窗口加载时依次约为 3494 和
2897 MiB，第二窗口关闭后约为 3588 MiB。约 691 MiB 的增量证明该区间发生物理页
回收，不代表所有 FD、窗口、共享内存和线程资源均已审计，也不是峰值测量。
完整进程页表遍历因 12 秒上限中断，结果明确标为 partial；不得把它解释为全量统计。
证据为 `native-20261121-34-shared-file-8g/` 的截图、`interaction-evidence.json`、
各 `*-buddy.json` 和最终退出记录。不能将增大内存表述为解决了峰值或失败回滚。

后续内存分析应统计
buddy 空闲页和各进程驻留 PTE，区分只读 ELF、私有页及共享帧；旧 bitmap 分配器
的 `frame_allocator.usable_frames` 在启用 buddy 时不是实际空闲页数。当前 fork
仍复制普通用户页，尚未实现写时复制；任何后续优化必须覆盖 fork 隔离、mprotect、
内核 user-copy 写入、跨核失效和失败回滚，不能以限制应用实例数规避问题。

运行器新增显式 `--app-log-level info` 对照，使用原版 `--log=info` 替代诊断
`--verbose`，不改应用文件或关闭扩展。info 不提供现用 trace 级 ready 标记，禁止
据此触发自动输入，需以真实画面和磁盘验证。第 35 轮将显式恢复旧固定图形模块并
使用 info 日志；这同时改变了模块和日志配置，不能仅据该轮变化归因于日志级别。
第 35 轮观察至约 507 秒仍只有空白原生窗口；原生移动、关闭后应用及 guest 均
以 0 退出，扩展没有报告，不能计作工作台通过。诊断文件为
`native-20261121-35-info-frozen/`。

第 36 轮保持 info、四核、8192 MiB 和其他参数，只将模块换成显式冻结的
`graphics-current.sys`（SHA-256 `fd7617f2…f0264`，与第 33/34 轮一致）。这次真实
工作台与中英文文件可见，短按输入的搜索名和保存标记均准确；关机磁盘内容严格为
原文件加 `xj380save36` 和换行，SHA-256 为
`2649352da8e71d11f0748a1feca673632731a30afb95dd8e1828ad9996defd57`。
本地扩展在真实 PID 18 执行并验证读回。正常界面确认仅含本线程测试文件的工作区
信任后，终端显示真实 `sh-5.3` 提示符；但 `pwd` 输入没有获得可见执行确认，因此
不计终端交互或外部文件监视通过，未发送外部修改命令。观察期结束由协调器结束
应用，`waited=0, wait_status=-1, application_clean_exit=false`，guest 正常关机。
串口无物理分配失败或用户缺页，但整体仍未验收。证据为
`native-20261121-36-info-current/interaction-evidence.json`、最终文件和截图。
info 模式下自动 `workbench_ready=false` 只说明 trace 标记未出现；实际可见性由
该轮目视截图单独证明，不能混用。一次模块对照也不足以判定 ABI 或时序根因。

当前固定内核另通过原有四核 24 项 IPC 回归并正常关机，证据为
`shared-file-ipc24-4-20261121/`，使用原固定图形模块 `12aa41fc…69cad`。
源码审查还发现独立的 fork 发布问题：`process_fork` 在关闭中断、禁用调度并持有
`create_thread_lock` 后分配 PCB、复制页表/VMA、做用户写入与 procfs 发布。应将准备
迁到已有可抢占 VM/进程生命周期机制，预分配队列节点，只保留短发布区，并覆盖
OOM、退出竞争、FD、父子隔离、vfork 与 TID 语义；不得更改既有 PCB/TCB 布局。
审查证据为 `fork-critical-section-review-20261121.json`，尚未实施该项，也未证明
它就是本轮终端或初始化迟缓的根因。

`native-20261120-10/` 使用稀疏页表修复后的固定内核，在 213.019 秒进入工作台，
原生标题栏操作可见窗口尺寸变化。Wayland 日志记录真实按键和 modifier 事件；
本轮命令面板/Quick Open 未显示输入文字，未取得扩展报告或应用正常退出。
guest 正常关机，协调器观察结束时主进程仍存活，不能视为应用退出成功。
重用的 hello.txt 与启动前哈希相同，因此本轮不计编辑保存。运行器现同时检查
初始/最终哈希，防止恢复镜像中的旧标记造成假通过，已修正本轮 result.json。

`fcntl(F_GETLK/F_SETLK/F_SETLKW)` 原先直接返回成功。现以 Linux x86-64 的 32 字节
flock ABI 查询、建立和删除真实进程记录锁，支持共享读锁、排他写锁、范围拆分/合并、
负长度、EOF、冲突、可中断阻塞和有界死锁检查。锁按 fsid/device/inode 匹配，匿名挂载
额外区分挂载身份；inode 尚未实现的后端返回 EOPNOTSUPP。内核不借裸 vnode 地址
当作所有文件的唯一身份。关闭任意别名、dup2 替换、close_range、exec 的 CLOEXEC
关闭及进程退出均释放相应进程锁；fork 不继承锁。分配、等待和回收在 spin lock 外进行。
未知 fcntl 命令返回 EINVAL，未实现 OFD 锁，不能据此宣称所有 Linux 文件锁均支持。

生产 FD 路径的 ASan/UBSan 回归覆盖硬链接别名、锁拆分/合并、访问模式、OOM 回滚、
fork、描述符 pin 延迟回收、关闭释放、信号/退出中断及死锁环。独立 Linux ELF
`59323a6e2be0ec21437be427da6c2024e95a303700e2afc0c232f694a978b4bd`
已在宿主 Linux、单核 XJ380、四核 XJ380 全部通过 22 项；两轮 guest 正常关机。
证据为 `record-lock-ipc-{1,4}-20261120/result.json`，固定内核为
`cfddd53fa0ad5e5d9feb8c80d430b13542b0151d49bb90f879310d1ea655e310`。
完整构建通过，日志为 `record-lock-seat-build-20261120.log`。
这解决了真实缺失的锁语义，是否消除原版 SQLite 错误由后续运行单独确认。

GTK 3 的上游行为检查确认，它在 wl_compositor 和 wl_data_device_manager 都出现后
才创建 seat。当前原创服务补充 v1 data-device manager、同连接 selection/source/offer、
MIME、server-created ID、取消和真实管道 FD 传输，以使标准工具包取得输入 seat。
独立 libwayland 客户端 ASan/UBSan 覆盖 UTF-8 管道内容、FD 关闭、取消和对象回收。
跨连接剪贴板与原生剪贴板互通、拖放仍未实现，不列为通过。实现只依据公开协议；
未复制或链接 GTK/其他 compositor 的实现，没有新增产品链接依赖。
参考：[Wayland data-device 协议](https://wayland.freedesktop.org/docs/html/apa.html)，
[GTK seat 所需 globals 行为](https://github.com/GNOME/gtk/blob/gtk-3-24/gdk/wayland/gdkdisplay-wayland.c)，
[Linux 记录锁语义](https://man7.org/linux/man-pages/man2/fcntl_locking.2.html)。

`out/vscode/diagnostics/native-20261120-7/` 使用固定 buddy 修复内核，原版 VS Code
在 279.121 秒报告工作台 ready。通过运行中的 QEMU HMP 注入真实原生键盘事件，
Quick Open 打开 `/users/vscodeprobe/project/hello.txt`，显示原有英文及中文 UTF-8 内容，
再全选输入 `xj380waylandinput`、保存、关闭文件并重开。截图记录保存标记消失和
重开后的实际内容；主进程最终 wait status 为 0，guest 正常关机，ext4 cleanup 为 0。
归档磁盘中导出的文件精确为这 16 个 ASCII 字节，无换行，SHA-256 为
`ecc955aa13b0682e466f350c4691979f0a7d0e400e5217015fc1b8dc06e745d2`。
独立人工记录为 `manual-edit-result.json`，`same_process_reopen_verified=true`；
该次尚未验证另一次启动，不能用同进程重开替代跨启动持久性验收。

该运行的 `ptyhost.log` 已确认调用真实 node-pty，失败为
`TTY initialization failed: uv_tty_init returned EINVAL`。生产 PTY master 原先缺少
TCGETS；ptmx / pts 的 stat 也被归类为普通文件。终端命令尚未执行，不能把输入
`echo xj380terminal` 当作通过。当前修复让主端复用真实 slave 属性处理，并正确返回
字符设备类型；Linux x86-64 的 TCGETS / TCSETS 系列仅复制 36 字节，内核及原生
ABI 继续使用 40 字节结构。新增原创生产代码 ASan / UBSan 测试和独立 Linux ELF
探针，覆盖页面末端、canary、原生 ABI、真实模式切换、双向 I/O 和错误回滚。
本次没有导入上游终端实现或新增链接依赖。修复后的真实 VS Code 终端结果另行记录。

新增 Linux PTY 探针又发现非阻塞读取仍会等待空队列：只有属性修复的两轮来宾
超时，保留为 `pty-ipc-{1,4}-20261120-2/` 的失败证据。现主从端在同一把 pair 锁内
判断队列、消费数据和处理非阻塞空队列；系统调用传递 pinned FD 的 O_NONBLOCK，
仍执行正常文件权限检查，不用先 poll 再读的竞争窗口。主端阻塞读取也在同一次
持锁区间消费数据，并可被信号中断。原生阻塞回调继续走相同队列实现。

`pty-host-20261120-2.log` 记录 PTY、管道和 FD lifetime 的生产代码 sanitizer 回归；
原生终端旧夹具缺少 xapi_OutputSerial 声明，补齐测试适配后，
`pty-native-terminal-host-20261120.log` 的原生终端与 Bash 启动测试全部通过。
完整构建通过，日志为 `pty-build-20261120-3.log`；固定内核 SHA-256 为
`42856f78f72174629b24ea8d2dbff917c2e0d161c554ea4c583c906d987da2bf`。
同一 Linux ELF SHA-256 为
`dce4434d7041e5d2e73a01dd5fb2aaad770a8370e1f15cc5edfc08b3035bd2d9`，
在宿主 Linux、单核与四核 XJ380 各通过 19 项，来宾正常关机；最终来宾证据为
`pty-ipc-1-20261120-3/result.json` 和 `pty-ipc-4-20261120-3/result.json`。
最初重新 staging 被宿主 DrvFS 读取 ENOMEM 打断；失败不计入来宾结果，后续显式
复用本线程已有 Linux 测试根。上述证明 PTY 基础路径，不能代替实际终端 shell 验收。

第 7 次仍使用测试 login、`--no-sandbox`、`--disable-extensions`、`--disable-gpu`
和关闭 shader disk cache；`vscode_acceptance=false`，普通桌面日常验收尚未通过。

`native-20261120-8/` 使用上述 PTY 内核，在 293.982 秒报告工作台 ready；随后
Quick Open 期间原版 GTK 在 `_gdk_wayland_display_get_scaled_cursor_theme` 断言
`cursor_theme_name` 非空失败。主进程 wait status 为 48896，guest 由协调器正常关机；
此轮记录 `FAIL`，终端及重启后文件显示未验证。保存文件最终哈希仍与第 7 次一致。
不能将工作台 ready 或恢复进新镜像的文件当作这次交互验收通过。

进一步核对 GTK 3.24.52 和 libwayland 1.26.0 上游实现：游标主题创建首先申请匿名
共享内存，`os_resize_anonymous_file` 调用 `posix_fallocate`。本轮 serial 中有未实现
的 Linux 285 号调用；缺失 fallocate 会令该路径失败，GTK 则没有设置主题名称。
当前补充 memfd 的 mode=0 真实帧预分配，保留旧内容、零填充新页并扩大文件长度；
帧或元数据分配失败不发布新大小或引用。grow seal 禁止扩展，其他未实现模式和
文件系统继续返回 EOPNOTSUPP。两套 syscall 入口与文件 IRQ scope 同步更新，
不导入上游实现，也没有新增链接依赖或游标主题数据。修复是否消除实际 GTK 崩溃，
仍需下一轮原版应用验证。

`cursor-allocation-host-20261120.log` 的生产内存文件 / syscall ASan / UBSan、两套
文件 IRQ 入口、PTY 和运行器回归通过；宿主同一 Linux ELF 的 20 项结果见
`cursor-linux-host-20261120/`。完整构建日志为 `cursor-allocation-build-20261120.log`。
同一探针随后在单核和四核来宾中各通过全部 20 项，并正常关机；最终记录为
`cursor-ipc-1-20261120-3/result.json` 和 `cursor-ipc-4-20261120-3/result.json`。
探针 SHA-256 为 `5e263517e2f11b75ebd324ca5f9cab48d88222ec6c5e2c6473fcaaeadab78cad`，
固定内核为 `ab0a87583c9b7fa039e6467d1fe98386e305b1ef5f1d950e33085322a5ab200a`。
新增项直接调用 Linux fallocate(285)，校验内容保留、长度、文件偏移、映射和 seals。
前两次报告受串口单条长度及有界 FIFO 丢记录影响，不能逐项核验；最终报告器逐行
限速输出，运行器仍要求所有预期记录和最终 PASS，未放宽成功条件。

`native-20261120-9/` 使用上述 fallocate 内核，在 302.938 秒报告工作台 ready。
Quick Open 成功打开恢复自第 7 次诊断的 `hello.txt`，显示已保存的文本；此前 GTK
游标断言本轮未复现。真实 node-pty 集成终端显示 `sh-5.3#`，执行
`echo xj380terminal` 并输出正确结果。通过 shell 写入 `pty.txt`，随后用 Bash builtin
`read` 读回；Explorer 也显示新文件。阻塞 `read` 后按 Ctrl+C，终端显示 `^C`
并返回提示符。`echo $COLUMNS $LINES` 显示 `49 8`。输入中出现重复字符，最终文件
实际为 `xj380ptyfilllle\n`，不能据此声称精确文本输入已通过。

该轮后期出现长时间停顿，尺寸变化和正常关闭没有完成。两次实际 CPU 栈采样
`panel-stall-tasks{,-2}.json` 显示某 CPU 在持有全局内存操作锁时执行
`find_user_mmap_range` / `translate_address`；其他 CPU 等待该锁。共享工作区随后由
其他工作流补充稀疏页表遍历，本线程未覆盖该修改；新冻结内核包含此修复，但仍需
原版应用验证。第 9 次来宾最终正常关机并归档磁盘，协调器记录 `waited=0`、
`wait_status=-1`，即观察结束后终止仍存活的子进程，不能算应用正常退出。
`manual-interaction-result.json` 与截图保留上述局部交互证据。
该轮仍有 shell environment timeout、agentHost SQLite locking protocol 错误和 PTY
heartbeat timeout；依然是测试 login、禁用沙箱 / 扩展 / GPU 的诊断，
`vscode_acceptance=false`。恢复文件进新镜像也不是同一磁盘的独立冷启动验收。

PTY 的 `TIOCSWINSZ` 现在由主从端共同更新实际尺寸，只在尺寸变化时向前台进程组
发送 SIGWINCH；信号发送在释放 pair 锁后进行。生产函数 ASan / UBSan 回归、mmap
hint、稀疏页表及 Unix 消息回归见 `pty-resize-host-20261120.log`，完整构建见
`pty-resize-build-20261120.log`。同一独立 Linux ELF 在宿主 Linux、单核及四核
XJ380 来宾中各通过全部 21 项；来宾逐项报告且正常关机，结果为
`pty-resize-ipc-1-20261120-2/result.json` 和
`pty-resize-ipc-4-20261120-2/result.json`。新增项通过真实 fork、控制终端及信号处理
验证跨端尺寸可见、变化才通知、同尺寸不重复通知。探针 SHA-256 为
`dd57ea2fb3bf9c898f8484ef51c4ec7928711fde2b1d3782ee154086cc256578`，
冻结内核为 `6425d0db4fb565786b4bcbd4c269e02c8d1a101ec3247f64432a0a286166d37f`；
图形模块保持固定软件版本，不依赖其他工作流的 GPU 中间产物。

本机宿主重启后，早先 `/tmp/xj380-*` 证据目录和已验证软件模块的临时副本均已消失。
下文保留的 `/tmp` 路径仅说明历史运行，不再是当前可复查材料；不能据此声称本轮
guest 已通过。新证据存放在被 Git 忽略的 `out/vscode/diagnostics/`。

重启后已重新通过 `wayland-host-20261120.log` 的 2 项真实 libwayland / ASan / UBSan
测试、`pipe-host-20261120.log` 的 2 项生产 ioctl 测试，以及
`graphics-runtime-host-20261120.log` 的 7 项运行时完整性 / GIO PNG 测试。
`ipc-host-20261120/result.json` 与 `host-result.txt` 重新验证同一 SHA-256 的独立 Linux
ELF 的 18 项宿主基线；这不是本轮单核 / 四核 guest 结果。

`native-20261120-2/` 在内核启动早期因宿主 DrvFS 对正在追加的串口文件返回
`ENODATA` 而被运行器中断，尚未启动 VS Code。运行器现把实时串口和控制 socket
放在自有 Linux 临时目录，结束后将串口归档到持久证据目录，并保留最初异常。
后续运行的 `command.json` 记录实时串口路径；测试根也可放在 Linux 临时目录，
最终镜像、初始镜像哈希、结果、导出的文件和输入过程截图仍保存到指定证据目录。

重启前 `python3 tools/gen_ninja.py --out build.ninja` 与完整
`./ninja -f build.ninja all -j8` 通过，日志为
`/tmp/xj380-vscode-fionbio-build-20261120.log`，该历史日志现已丢失。图形驱动仍由其他
工作流推进；历史 guest 固定已验证的软件模块，重启后的诊断使用哈希
`12aa41fc172baded12f8dce06071457b1362323d1618347b7601dd2935269cad` 的图形模块。
该模块在后续第 4 次诊断中通过 CPU 显示路径显示了原生工作台窗口；
这不代表 GPU 驱动或硬件加速验收通过。
生产代码的宿主测试涵盖 Unix socket、SCM_RIGHTS、
内存文件、tmpfs、PR_GET_NAME、ppoll 信号掩码和退出保护边界。图形运行时另有 7 项
归档/完整性测试，验证选中数据、必需许可、配置和 DSO 不能通过删除或重写 manifest
绕过固定哈希；拒绝选中 symlink、重复数据、路径穿越及发布/原生链接范围篡改。
真实完整 stage/verify 为 94 DSO、53 个选中上游数据文件、261 个被追踪文件，
其中新增的三项为原创 PNG MIME 配置。真实 GIO/GdkPixbuf 在隔离宿主 MIME 数据的
子进程中成功识别并解码内存 PNG 流。

同一独立 Linux ELF 在宿主 Linux、单核和四核 guest 中通过 18 项：凭据、
SCM_RIGHTS 的关闭/PEEK/CLOEXEC、跨进程共享文件偏移、memfd 共享与私有映射、
大小 seals、fork/传递 FD/关闭/unmap 生命周期、tmpfs 共享映射与 unlink 后保活、
seqpacket 消息边界与半关闭、PR_GET_NAME 的 16 字节边界、ppoll 临时信号掩码与
sigreturn 恢复、真实 clone 线程的 `/proc/self/task` 链接数 3→4→3、私有及共享页面
在 `PROT_NONE` 下的 fork/恢复/DONTNEED/unmap，以及 `/proc/self/fd` magic link 的
stat/fstat/newfstatat 身份与 nofollow。新增覆盖真实执行时间的线程/进程 CPU 时钟、
`FIONBIO` 的管道非阻塞读与 dup 共享状态，以及真实 fork 后 stream/seqpacket 的
`SCM_CREDENTIALS`；后者明确区别于连接建立时的 `SO_PEERCRED`。
查询 socket/pipe 后仍验证实际通信。

```sh
python3 -m unittest discover -s tests -p 'test_unix*.py'
python3 -m unittest discover -s tests -p test_pipe_available.py
python3 -m unittest discover -s tests -p test_socket_options.py
python3 -m unittest discover -s tests -p test_vscode_graphics_runtime.py
python3 tests/run_unix_message_qemu.py --cpus 4 --graphics-module /path/to/verified/graphics.sys
python3 tests/run_unix_message_qemu.py --cpus 1 --graphics-module /path/to/verified/graphics.sys
python3 tools/vscode_graphics_runtime.py verify /path/to/owned/test-root
```

四核：`/tmp/xj380-unix-message-qemu-z4vi5ub4/result.json`；
单核：`/tmp/xj380-unix-message-qemu-3e3h9vfe/result.json`。二者均正常关机。
内核 SHA-256：`271a29e44627008bb12bbc0beda90adca29b1be6b1fa0e348b985bffac6068f5`；
探针 SHA-256：`60e155ca5309f35108b83059559fb4e2ed3bcd0fc920e3a687bd730aebdbe01c`。
两项运行明确覆盖临时镜像的 graphics 模块，使用已验证的软件模块 SHA-256
`25a295a60c5376960b32894a91c5112991ea1eccf838f1e5235c7fa5caa40b0c`。
这是避免并行驱动开发的中间产物阻止 ABI 探针启动，不能作为当前 GPU 驱动验收。
这些是本机临时证据位置，不能替代可归档的发布验收材料。

`native-20261120-4/` 使用上述固定内核和当前图形模块，显示了完整原生工作台。
恢复的原版日志明确记录 `2026-11-20 02:15:52.498 window#load: window reported ready (id: 1)`，
随后 `renderer.log` 记录了真实 Ctrl+P 派发及 `workbench.action.quickOpen` 执行。
从命令派发到搜索启动约 13 秒，原自动脚本在 3 秒后即输入文件名，不能据此判断
键盘事件丢失。恢复的项目文件没有保存目标标记，因此仍未通过编辑保存。
该次运行被第二次宿主重启中断，未正常关机；持久镜像的只读提取副本经
`e2fsck` 重放 journal 后导出到 `native-20261120-4/recovery/`。
其中 `result.json` 标记 `INTERRUPTED_HOST_RESTART`，保留日志和文件，但不记为通过。

`native-20261120-5/` 改从 DrvFS 上的持久镜像启动，两个 Electron 子进程在读取
`/apps/vscode/code` 时遇到 AHCI `-EIO`，ELF 加载失败并以 127 退出；主进程随后
以 134 退出，文件系统关机同步也返回 `-EIO`。未生成 `diagnostic.done`，结果为 FAIL。
不能把这次故障解释为用户配置或图形协议问题。宿主针对同一磁盘范围的并发
`pread` 未复现错误，尚未确定底层失败原因。

后续诊断将实时串口、控制 socket 和活动磁盘全部保留在 Linux 文件系统，启动前
归档初始镜像，QEMU 停止后归档最终镜像；每 5 秒持久化串口和 RUNNING 检查点。
`disk_archive_complete` 区分最终磁盘是否已归档。若宿主重启，仍可能丢失尚未归档
的活动磁盘写入，不能把初始镜像或 RUNNING 检查点当作编辑保存证明。
重用测试根会先清除上次 stdout、stderr 和完成标记，避免把旧日志误识别为本轮 ready。
非零子进程退出也必须记录为 FAIL；关闭沙箱、禁用扩展和替换 login 的运行仍只是诊断。

`native-20261120-6/` 使用 Linux 活动磁盘成功加载了两个 Electron 子进程并创建原生窗口，
未记录宿主 `pread` / `pwrite` 错误。该次运行仍因 DrvFS 写入串口检查点返回 `ENOMEM`
而由运行器中止，未到工作台 ready，不代表来宾崩溃。现对检查点的临时
`ENOMEM` / `ENODATA` / `EAGAIN` / `EINTR` 保留 Linux 完整副本并下次重试，记录错误次数；
`vscode-runner-host-20261120.log` 验证旧检查点不被破坏、来宾诊断可继续及后续归档恢复。

该次保存的 `renderer-start-tasks.json` 同时记录了 TCB 和所有 CPU 的实际寄存器：
CPU 3 正在 `buddy_free_zone+0x130` 的空闲链表扫描循环中，CPU 2 正在
`free_frames+0x1f4` 等待同一 zone 锁。调用链分别来自等待子进程后的地址空间回收
和 exec 后的旧页表释放。该证据支持修复碎片化下的伙伴查找成本；不把 TCB 保存的
旧上下文直接当作正在执行的 CPU 指令，也不据一次采样宣称所有 UI 延迟均已定位。

`OpenXJ380/kernel/memory/buddy.cpp` 现为每个物理帧索引保存一字节的空闲块阶数，
并在空闲块内部保留双向链表指针。伙伴成员检查和摘链无需扫描无关空闲块，仍由原有
zone 锁保护；不改公开分配接口或 PCB / CPU 布局，不新增链接依赖。
`buddy-freelist-host-20261120.log` 的生产代码 ASan / UBSan 回归验证 4,096 页、
10,000 次随机操作、完整合并与所有权检查；移除 2,048 项碎片链表中的尾部伙伴只访问
7 次块元数据。该计数是确定性的复杂度验证，不是实际 UI 性能基准。

新内核 `140cc6d484caee0de09b6045573cb3e00a300c77d11ef86749bcd35636abaa5f`
已通过完整 `ninja all`（`buddy-build-20261120.log`）和 12,100 项启动内存检查。
同一独立 Linux 探针在单核与四核来宾中各通过 18 项并正常关机，证据分别为
`buddy-ipc-1-20261120/result.json` 和 `buddy-ipc-4-20261120/result.json`。
原版 VS Code 的新一轮诊断使用该固定内核，编辑保存结果单独记录。

Electron zygote 曾阻塞在 `ForkWithRealPid`：旧 `SO_PASSCRED` 返回成功却没有
逐消息凭据。现在 stream 发送按发送者记录有界凭据范围，seqpacket 记录包凭据，
接收按读取边界返回 `SCM_CREDENTIALS`；支持 PEEK、partial read、与 SCM_RIGHTS
混合以及控制区截断。显式身份必须真实，未实现 Linux 特权伪造例外。凭据队列上限、
poll、FD 回滚和分配失败由生产代码 ASan/UBSan 回归覆盖；未扩大 socket provider ABI。

原版 VS Code 已在 `/tmp/xj380-vscode-passcred-20261120-3/live.png` 显示完整工作台、
菜单、资源管理器与原生外框。该四核 8 GiB 诊断正常关机，但原输入在首窗口后 30 秒
发送，早于工作台 ready，文件标记没有保存。该运行仍有 UtilityProcess
`open ENOSYS`，由 libuv 在普通管道上调用 `ioctl(FIONBIO)` 引起。现已将这个操作接入
pinned open-file description 的真实状态，保持 dup 共享、CLOEXEC 独立及故障回滚；
没有给管道 ioctl 返回伪成功。工具现等待原版 VS Code 的真实
`window reported ready` 后才执行 Quick Open、编辑和保存，并记录按键时间。

4 GiB 的一次后续启动出现明确物理内存耗尽；8 GiB 用于继续诊断，不作为已解决
内存效率或 OOM 回滚的证明。编辑保存之后，内存工作优先检查只读 ELF 段共享、
fork 复制开销及分配失败回滚；以实际峰值物理页和失败后桌面仍可用为验收条件。
这属于 VS Code 多进程运行的基础工作，与游戏接入无关。
这一早期内核的原生 ext4 `MAP_SHARED|PROT_WRITE` 返回 `EOPNOTSUPP`，诊断器曾
显式关闭 Chromium shader disk cache。后续共享文件写回进展见第 31 轮之后的独立
探针与固定内核记录；shader cache 的真实应用回归仍需单独验证。

修复的实际原版启动故障包括：seqpacket 创建、ppoll 非空 mask、`PR_GET_NAME`
向 16 字节目标写入 32 字节造成的 canary 损坏，以及 exit/exit_group 永久 park 前
未离开 syscall 保护边界。后者修复后，初始化线程能真正退出，原版连接 Wayland。
其后的 Electron 断点实测把 `0xffffffda` 当成映射地址：旧 tmpfs 的 int dummy 被
当作指针回调调用，使 `-ENOSYS` 零扩展。现在 tmpfs 使用原创 memfile 的共享帧后端，
文件读写与映射一致；unlink 只移除名称，最终 FD 关闭与最后 PTE 释放分别回收所有权。
命名空间、I/O 和映射通过可抢占递归 VM gate 串行化，分配与回收不再持有旧 tmpfs spin lock。
仍拒绝尚未实现的跨 EOF 映射和需远程撤销的带映射截断，不返回伪成功。

`PROT_NONE` 曾清除 present 位却保留物理帧，恢复权限又因地址不可翻译而跳过该页，
导致 Electron 在恢复后的地址发生 protection fault。现在由真实分配/共享帧标志识别
这类 dormant 叶项，保护恢复、fork、DONTNEED、unmap 和地址空间回收保持帧所有权。
`/proc/PID/fd/N` 的跟随 stat 直接取得独立 FD operation pin，读取实际 vnode metadata；
不会把 `socket:[…]` 等展示文本当路径打开，也不会关闭匿名端点。

VS Code 锁定版本 `1.147.0`、提交 `8a14f0cc1b08d531eb83255ea3764ae22aa932b5`；
官方归档 SHA-256：`6fd8b14600f2a8ddb8b4833d8bf288f3dc4c34b2878d2c6c3fec7e16c81023bc`；
原版 code ELF SHA-256：`c9b5e01f7a13f7fcf11b378a8918856ba3e9aa27fc75d0cb85be695fdfa1c925`。
桌面依赖 profile 为 36 ELF roots / 123 objects；微软认证的两个可选 native 模块闭包
仍未提供，完整包 profile 继续拒绝。未修改或替换原版 code 与随包模块。

`tests/run_vscode_qemu.py` 当前仍为诊断器：替换测试 login，使用 `--no-sandbox`、
`--disable-extensions` 和 `--disable-gpu`，始终写出 `vscode_acceptance=false`。
`/tmp/xj380-vscode-allocator-20261120-1/allocator-failure.json` 保存了原版内存校验的
实际寄存器和调用栈。修复 tmpfs 后原版已越过此检查并启动后续子进程。
`/tmp/xj380-vscode-procfd-20261120-2/result.json` 记录后续诊断：四核 guest 正常关机，
原版主进程在 `clock_gettime(CLOCK_THREAD_CPUTIME_ID)` 失败后触发 SIGTRAP，
wait status 为 34048；软件 GPU 不再报告之前的 proc_util magic-FD stat 检查失败。
这次诊断后已实现真实线程/进程 CPU 时钟，并通过独立 ELF 的执行、睡眠不计费和
线程聚合回归。后续已出现真实 VS Code 工作台；见下面的新证据。
编辑保存、跨启动重开、终端和扩展宿主重启的新证据见本节开头；popup/subsurface、
剪贴板、IME、普通桌面启动、长时间响应与 Xwayland 尚未验收，不能把诊断进展报告为日常可用。

一个额外回归 `test_installer_managed_root` 在当前共享工作区因宿主夹具缺少
IN_CREATE/IN_MODIFY、VfsCreationGuard 和 inotify 钩子定义而编译失败；其使用的
私有安装器 tmpfs 段未被此次运行时 tmpfs 修改。私有 bootstrap staging 测试通过。

## 早期 IPC 证据：2026-11-19

修正了 Linux `recvmsg(MSG_CMSG_CLOEXEC)` 的输出标志，宿主 ASan/UBSan 的 Unix
地址、凭据、socketpair 和 SCM_RIGHTS 三组测试通过。完整 `ninja all` 通过。

独立 freestanding Linux x86-64 ELF 使用 Linux syscall，不依赖原生图形 shim；同一
ELF 先在宿主 Linux 执行，再由测试会话身份在 XJ380 中执行：

```sh
python3 -m unittest discover -s tests -p 'test_unix*.py'
python3 tests/run_unix_message_qemu.py --cpus 4
python3 tests/run_unix_message_qemu.py --cpus 1
python3 tools/vscode_runtime.py inspect --output out/vscode/package-inspection.json
```

两种 guest 配置均通过 credentials、sender-close/PEEK/CLOEXEC、跨进程 FD 与共享文件
偏移三项，并由 guest 正常关机。此证据未覆盖 pathname/abstract Unix 连接、共享
内存、Wayland 或 VS Code 窗口。

四核证据：`/tmp/xj380-unix-message-qemu-jwness97/result.json`；
单核证据：`/tmp/xj380-unix-message-qemu-mjcdyvlv/result.json`。
内核 SHA-256：`2765691668157c5e45a5f25e6c4bb70e4cf249fceb2995f4c9610d877627877f`。
Linux 探针 SHA-256：`d8b634fb2c5935d93fcccceb814ac8d61b800ff6514ac36f70dcf8d846691ca4`。
临时路径仅是本机证据位置，后续重跑会产生新的路径。

VS Code 锁定版本 `1.147.0`、提交 `8a14f0cc1b08d531eb83255ea3764ae22aa932b5`；
已核对官方归档哈希与包内身份，检查到 38 个 ELF 和 39 份 legal 文件。
早期包检查结果在 `out/vscode/package-inspection.json`。后续真实 guest 诊断状态以上面的
2026-11-20 记录为准；早期包检查不作为图形窗口或日常使用验收。
