# Minecraft Java 服务端

目标是在 XJ380 的 Linux 兼容层内用开启 JIT 的原版 OpenJDK 17 运行原版 Minecraft
Java 服务端，并让宿主机的同版本正版客户端加入和正常游玩。首轮固定 Minecraft
**1.20.4**；安装包 URL、长度、SHA-1 和 SHA-256 见 `resources/minecraft17/runtime.lock.json`。
客户端和服务端版本必须一致。

## 可选安装

```sh
python3 tools/jdk_runtime.py fetch
python3 tools/minecraft_runtime.py fetch
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja all -j8
IMAGE_MINECRAFT17=1 VDISK_IMAGE=out/XJ380-minecraft.img \
    VDISK_ROOT=/tmp/xj380-minecraft-root ./ninja -f build.ninja vdisk
```

`IMAGE_MINECRAFT17` 默认关闭，开启时同时安装固定的 JDK 配置和未经修改的官方服务端
JAR。`IMAGE_MINECRAFT17=1 ./ninja prepare` 准备同一份缓存；Minecraft 缓存默认为
`Bf/minecraft-cache`，可用 `MINECRAFT_CACHEDIR` 改变位置。镜像和安装器使用公共的系统
staging 入口。安装本身不会创建世界、接受条款或启动服务器。

Minecraft 是独立用户态软件，不链接进内核、模块或 XAPI。软件条款和来源见
`resources/minecraft17/SOURCE.md`；官方 JAR、客户端账户、世界和玩家数据均不提交到 Git。

## 在 XJ380 内运行

为虚拟机分配 4 个 vCPU、至少 4 GiB 内存，在兼容终端的用户目录中创建独立实例。阅读并接受
[Minecraft EULA](https://www.minecraft.net/en-us/eula) 后，在该实例内保存 `eula=true`：

```sh
mkdir -p minecraft-1.20.4
cd minecraft-1.20.4
printf 'eula=true\n' > eula.txt
minecraft17 "$PWD"
```

`minecraft17` 以原版 JAR 的 `nogui` 模式运行，使用既有 `java17` 显式兼容配置，默认
`-Xms512m -Xmx2g`，保持默认 JIT。可通过 `MINECRAFT_MAX_HEAP` 设置最大堆；额外 JVM
参数可使用 JDK 支持的 `JDK_JAVA_OPTIONS`。当前兼容配置和限制见 `docs/JDK17.md`。

实例中的 `server.properties`、`eula.txt`、`libraries`、`versions`、日志、世界与玩家数据
均留在用户目录。原版服务器启动时自行解包其内置库。四核、4 GiB 客体可先试
`view-distance=8`、`simulation-distance=4` 和 `max-players=4`；客户端视距也需至少为 8。
视距扩大后需要生成、加载和发送更多区块，应结合实际世界观察耗时与内存。
调整实例的 `server.properties` 后正常保存并重启服务器，安装工具不会替用户改写该文件。
保持 `online-mode=true`，并确保客体能访问正版登录验证服务。该原版服务端的认证库
显式使用直连，通用 Java `https.proxyHost`、`https.proxyPort` 参数不会代理这些请求。
无法直连时，需要在客体网络路径上提供转发，并保留 TLS 证书验证。

## 宿主机连接

服务端默认监听 TCP 25565。QEMU 用户网络的本机转发配置示例：

```text
-m 4096 -smp 4 -netdev user,id=net0,hostfwd=tcp:127.0.0.1:25565-:25565 -device e1000,netdev=net0
```

确认服务端输出 `Done (...)! For help, type "help"` 后，在宿主机的官方启动器中创建
独立的原版 1.20.4 配置，选择独立游戏目录，在多人游戏中连接 `127.0.0.1:25565`。
WSL 与 Windows 的网络模式可能影响本机转发地址，需要从运行客户端的宿主机验证连通性。

本机诊断使用 QEMU 的 `guestfwd` 将两个认证域名的 TLS 字节流送入宿主机的 HTTP CONNECT
代理。对应域名的地址覆盖仅写入独立测试镜像；原版 JAR、正版验证和证书校验保持启用，
转发程序不解密或记录登录请求。`guestfwd` 的逐连接命令模式见
[QEMU 文档](https://www.qemu.org/docs/master/system/qemu-manpage.html)。普通可选安装不会
设置这些测试环境的地址覆盖。

服务器控制台输入 `save-all flush` 保存，输入 `stop` 正常退出。重启使用同一个实例
目录；替换启动镜像前应先保存和导出实例数据。

## 验收结果

原版 **Minecraft 1.20.4 + Temurin OpenJDK 17.0.21+9** 已在 XJ380 内完成本轮验收。
配置为 4 vCPU、4 GiB 客体内存、2 GiB Java 最大堆、既有 `java17` 显式兼容配置和
默认 JIT；使用普通世界、`view-distance=4`、`simulation-distance=4`。

- 官方服务端与宿主机官方客户端包均核对了 Mojang 元数据中的长度和摘要。
- 最终构建正常退出时，代码缓存统计包含 **13,797 个已安装 JIT 方法**，编译器仍启用。
- 宿主机真实客户端完成正版认证、进入世界、按键移动，以及鼠标放置和破坏方块。
  服务端坐标和方块条件检查独立确认了实际变化。
- 正常断开后可以重新加入。保存、正常停止并在同一 ext4 磁盘上重新启动后，
  玩家 NBT 的完整字节摘要保持一致；位置、朝向、物品栏、生命、饥饿、经验和测试
  方块均通过核对，客户端也再次实际登录并载入恢复的状态。
- `online-mode=true`、`enforce-secure-profile=true` 和原版 `max-tick-time=60000`
  保持启用。官方服务端 JAR 保持原样，默认 JIT、正版验证、原版超时和看门狗全部启用。

本地验收证据汇总在 `out/minecraft/acceptance-summary.json`，关联了构建身份、实际
日志、客户端画面和落盘数据。账户凭据、官方 JAR、世界、玩家数据和磁盘镜像均不
提交到 Git。服务器的世界目录应按普通实例数据备份；结束后使用 `stop` 正常退出。

TCG 下已观察到服务端启动计时约 65–101 秒，停服后的大堆页面回收约需 3–4 分钟。
缺少 udev、部分 sysfs 和网卡枚举会产生警告，已验证路径使用默认 NIO 网络后端。
初始单核 TCG 详细编译日志诊断曾出现客户端超时和原版看门狗终止；这些记录保留为
失败。本轮通过的运行配置使用四核和轻量代码缓存、GC 统计，验证范围为单个宿主机
客户端的普通世界游玩；大量详细编译日志单独用于诊断。

## 兼容修复与回归

旧 `/tmp` 映射回调曾把返回 `int` 的占位函数转换成返回指针的回调，将错误码当成
地址，导致 Netty 本地库加载失败时的清理误删 JVM 映射。修复使回调返回完整指针
宽度的错误；`tests/test_tmpfs_mmap_error.py` 在旧回调上失败、修复后通过，
`tests/linux_tmpfs_mmap.c` 在客体内确认正确错误码。

Netty 创建 TCP 通道需要读取 `SO_SNDBUF`、`SO_RCVBUF`。网络模块现在返回后端实际
配置的 TCP 容量，发送队列剩余空间不影响查询结果；未实现的选项继续返回错误。
回归为 `tests/test_minecraft_socket_buffers.py` 和 `tests/linux_minecraft_socket.c`。

大块分配重试需要为新 arena 的元数据预留空间。`tests/test_heap_retry.py` 将生产
分配包装器与项目实际分配器链接，覆盖 64 MiB 的 malloc、realloc、对齐分配和溢出
拒绝；扩展时增加一页余量，保留原有堆上限及 IRQ 保存、恢复规则。

`tests/JavaLargeHeapProbe.java` 还验证了 2 GiB 最大堆下保留 1 GiB Java 对象和
128 MiB 直接缓冲区，垃圾回收后逐页校验正常。

## 实时交互与 TCP_NODELAY

Linux 兼容层原先对 `setsockopt(IPPROTO_TCP, TCP_NODELAY)` 返回成功，却没有把选项
交给网络提供者。[Netty 默认会请求关闭 Nagle](https://netty.io/4.1/xref/io/netty/channel/socket/DefaultSocketChannelConfig.html)，
这条路径不能仅返回成功：网络模块需要在 TCP/IP 核心锁内实际设置或清除 PCB 的
`TF_NODELAY`。修复保留其他既有选项行为；非 TCP 端点返回错误，缩小布局的监听
PCB 不进入标志写入路径。

宿主回归覆盖启用、关闭、非零值、用户复制失败、非法长度、UDP 和监听端点。
旧版生产函数会被新增断言拒绝；真实客体中的 `linux_minecraft_socket.c` 还通过
Linux ABI 验证了选项状态往返。部署前正常保存并停止服务，导出并校验完整实例后
再启动修复版本，原镜像保留作恢复依据。

短连接状态查询不等同于连续游戏流量。本轮在探针客户端同样开启 `TCP_NODELAY`、
预热并各取七次空闲样本时，状态响应中位数为修复前约 14.3 毫秒、修复后约
14.9 毫秒，未证明短连接明显加速。新实例的首次预热波动和早期客户端未关闭 Nagle
的样本均保留，不用于声称生物移动或攻击延迟已解决；这些体验仍需结合真实游玩、
持续数据包、tick 长尾和 GC 分别验证。记录位于本地 `out/minecraft/latency-candidate01`
及 `out/minecraft/server-qemu-12`，不包含在提交中。

后续独立小包对照包含真实 Windows TCP 接收端：每 20 毫秒发送一帧，开启 NODELAY
的一轮接收间隔最大约 26 毫秒，未复现数秒排队。该短时测试仍不能证明游戏长尾
已解决，用户实际游玩继续报告明显波动；在线 tick 样本曾出现约 513 毫秒的 P99。
JFR 在线诊断期间出现原版 watchdog 终止，输出记录文件为空；该轮保留为失败，
未关闭看门狗或放宽超时。已保留完整磁盘备份，并从同一磁盘恢复服务；进一步
内核性能变更需先通过独立副本验收。

## CPU 身份查询开销

KVM 下反复执行 CPUID 会增加调度、内存操作和系统调用开销。支持 RDPID 的 CPU
现在可使用启动时写入并回读校验的 IA32_TSC_AUX 标记。快速路径在完整拓扑及所有
在线 CPU 校验完成后启用；不支持的 CPU、错误回读和非法标记保留原有查询路径。
用户 GS、入口 ABI 和 HPET 时钟来源保持原有契约。

独立四核 KVM 副本通过客体内 javac、可执行 JAR、六项 Java 回归及 C1/C2 机器码
检查，还完成了多终端与控制中心检查。单核检查和显式屏蔽 RDPID 的四核回退检查
使用相同的原版 JDK 及兼容配置，结果记录于本地
`out/minecraft/latency-candidate02`。该目录还保留构建身份、寄存器校验和原生微测试。
微测试用于验证热路径成本，不能据此换算生物移动或攻击的实际改善倍数。

## 视距与地图负载试验

本机试用将服务端视距从 4 调整为 8，模拟距离保留 4。运行镜像放在 WSL 原生
ext4 的 `~/.local/share/xj380-minecraft/instances/`，保留 4 vCPU、4 GiB 客体内存、
2 GiB 最大堆和既有 Serial GC 配置。镜像属于持久实例数据，应单独备份；复制或
替换镜像前先正常停止服务。QEMU 的写入缓存模式、客体同步写入和原版看门狗保持启用。

独立副本使用相同世界种子，在此前没有区域文件的位置强制加载 4×4 个目标区块，
逐个确认完成；保存并确认所有目标区块卸载后再重载。生成过程还会处理相邻区块，
不能把目标数量当成全部生成工作量。单轮墙钟记录如下，单位为秒：

| 配置 | 新地形完成 | 已保存区块重载 | 移除强制加载后的同步保存 |
| --- | ---: | ---: | ---: |
| 4 vCPU，Windows 挂载盘 | 16.3 | 6.7 | 39.7 |
| 4 vCPU，WSL 原生 ext4 | 26.4 | 5.8 | 24.7 |
| 8 vCPU，WSL 原生 ext4 | 29.3 | 6.8 | 31.8 |

各轮 JVM 的启动后等待时间和宿主负载不同，以上不是稳定加速比。原生磁盘轮的重载、
保存耗时较低，但没有证明新地形生成加速；8 核也未显示收益，因此正式试用仍采用
4 核。扩大视距会增加生成、加载和发送工作，首次进入新区仍需继续观察。

G1 独立预检通过了版本、javac、JAR、六项 Java 功能、同步 JIT 和大堆逐页校验，
但 Minecraft 对照在最后一次同步保存期间触发了原版 60 秒看门狗，退出码为 1。
该轮生命周期验收失败，原因仍待定位，未采用 G1 配置。原版 JAR、同步写入、正版
验证和看门狗没有为通过试验而更改。

本地证据位于 `out/minecraft/terrain-candidate01` 及各 `terrain-*` 实例目录，包含
完整失败记录。冻结内核的普通短包 RCON 路径尚未通过；私有测量填满接收窗口，
避开 `BufferedInputStream.available()` 的 Socket `FIONREAD` 查询。该传输用于
地图计时，不能视为普通 RCON 客户端兼容性验收；正式实例保留 `enable-rcon=false`。

后续宿主机实际游玩中，用户确认 8 区块视距正常，加载速度有明显提升，主观体验
接近创造模式飞行速度；仍可追上区块刷新边界并卡进地形，因此不能视为新区生成
吞吐问题已经解决。本轮在相同磁盘上继续试用 `view-distance=12`，客户端视距也是
12，模拟距离保留 4。调整前正常保存并备份完整磁盘，启动前核对只有视距这一项
配置改变，启动后校验玩家数据和宿主机连接。12 区块档位的实际游玩反馈仍待确认。


## 固定初始堆与启动时预触碰

Minecraft 专用启动器默认令初始堆等于最大堆（均为 2 GiB），并启用
`-XX:+AlwaysPreTouch`。内存页的首次触碰和初始堆扩展成本移至启动阶段，启动时
会提前占用相应内存。`MINECRAFT_MAX_HEAP` 保留原有含义；新增
`MINECRAFT_INITIAL_HEAP` 可显式选择较小初始堆。Serial GC、非压缩引用及通用
java17 配置保持既有选择，原版 JDK 和 Minecraft JAR 的字节不变。

固定堆在新、旧内核上均已完成独立复测；最终采用包含日志清空优化的新内核。
下表对比原配置和最终组合。两种配置均为 4 vCPU KVM、4 GiB 客体内存、
2 GiB 最大堆、视距 12、模拟距离 4 和 WSL 原生 ext4 镜像。每轮启动后预热
90 秒，相同种子、相同顺序生成两处新区域；逐个确认 4×4 个目标区块卸载后
才开始重载计时。生成还包含邻近区块工作。单位为秒，均为“原配置 → 固定堆预触碰”：

| 区域起点 X/Z | 新地形完成 | 已保存区块重载 | 最后同步保存 |
| --- | ---: | ---: | ---: |
| 20000 | 16.0 → 14.2 | 3.1 → 4.8 | 23.9 → 22.3 |
| 24000 | 14.1 → 8.6 | 4.5 → 3.1 | 23.6 → 20.5 |

每处区域仅一轮配对测量，以上不是稳定加速比；生成有改善，重载与保存仍有波动。
两轮均完成同步保存和正常停服。原版看门狗 60 秒、正版验证及同步区块写入继续启用。
部署从正常停止后的最新世界导出，保留原镜像与完整备份，并核对玩家与宿主连接。

压缩引用虽通过 Java、C1/C2、大堆和实际服务检查，地图生成和重载却更慢，未采用。
日志优化单独运行时没有明确改善生成；固定堆在原内核上生成更快，但最后两次保存
合计约 55.8 秒，其中一次 31.1 秒。最终组合的保存合计约 42.8 秒，因此选择整体
表现较均衡的组合；这些有限测量不能给出各因素的稳定独立加速比。

WriteSession 将已完成持久写回的日志清空推迟到显式同步或下一事务，提交刷新从
六次降至五次。日志锚点、提交槽失效、日志数据、提交记录及最终数据写回的必要
顺序保持；fsync、写会话关闭与卸载仍执行真实刷新。保留日志可幂等重放。新内核
通过系统内 javac/JAR、普通与强制 JIT 六项 Java 回归、C1/C2、大堆逐页校验，以及
带非零日志起点的真实磁盘重启。存储验证覆盖连续变短事务、序号回绕、校验损坏、
同步失败和写入／刷新断点；Linux 独立重放 1、2、4 KiB 块大小与各支持校验格式。

测量曾发现当前系统中的原版包在第二处区域执行 `forceload remove all` 后仍保留
最后一个强制标记，原因尚未归因于上游或兼容层。正式对照改用坐标范围移除，
核对标记归零后逐个确认卸载。RCON 继续使用私有补齐窗口，普通短包的既有限制
未扩展；正式服仍关闭 RCON。验收期间宿主 WSL 曾重启，原实例先完整备份再恢复，
中断轮保留为中断记录。

本地证据：`out/minecraft/load-journal01/final-selection.json`、
`terrain-compact-control04`、`terrain-pretouch01`、`terrain-pretouch-accepted01`，以及未采用方案的全部
构建、Java、断电、Linux 重放、真实磁盘重启和地图测量记录。mkfs 夹具显式构造
未初始化位图并通过 Linux-fsck，以覆盖不同宿主工具的初始化策略。
