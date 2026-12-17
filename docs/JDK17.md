# OpenJDK 17 Linux 兼容运行配置

本配置用于在 XJ380 的 Linux 兼容层中运行命令行 Java。固定包为 Eclipse Temurin
OpenJDK **17.0.21+9 / Linux x64 / HotSpot / glibc**，下载地址、源码版本及 SHA-256
见 `tools/jdk_runtime.lock.json`。JDK 是独立的用户态程序，未将其实现链接进内核或 XAPI。
原包的 `legal`、`notice`、源码包等内容随 JDK 保留；分发时仍需履行所选包的许可义务。

## 安装与启动

在 Linux x86_64 构建主机执行：

```sh
python3 tools/jdk_runtime.py fetch
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja all -j8
IMAGE_JDK17=1 ./ninja -f build.ninja vdisk
```

若需要保留现有主镜像，可指定独立输出和 staging 目录：

```sh
IMAGE_JDK17=1 VDISK_IMAGE=out/XJ380-jdk17-regression.img \
    VDISK_ROOT=/tmp/xj380-jdk17-root ./ninja -f build.ninja vdisk
DEBUG=0 KVM=0 SUDO=0 VDISK_IMAGE=out/XJ380-jdk17-regression.img ./ninja -f build.ninja justrun
```

四核复杂 JIT 回归使用 QEMU 10.2.4 的多线程 TCG；请将该版本的可执行文件目录加入 `PATH`。
本机原有 QEMU 6.2 的四核多线程 TCG 曾出现 JIT 指令更新异常，具体对照见下文；
单核结果与四核结果分别记录模拟器版本，不能混作同一环境。

下载缓存默认为 `Bf/jdk-cache`，可用 `JDK_CACHEDIR` 指定；普通镜像构建不自动下载 JDK。
`IMAGE_JDK17=1 ./ninja prepare` 也会准备固定包。`IMAGE_JDK17` 默认关闭，开启后原生镜像、
完整镜像和安装器的公共系统 staging 路径均安装相同版本。

在系统的兼容终端中执行：

```sh
java17 -version
java17 -cp /apps/java HelloWorld
```

在系统内编译源码，再用开启 JIT 的 Java 执行：

```sh
mkdir -p /tmp/hello-classes
javac17 -d /tmp/hello-classes /apps/java/HelloWorld.java
java17 -cp /tmp/hello-classes HelloWorld
```

将现场编译的 class 打包成可执行 JAR，再以默认 JIT 的 `-jar` 方式运行：

```sh
jar17 --create --file /tmp/HelloWorld.jar --main-class HelloWorld \
    -C /tmp/hello-classes HelloWorld.class
java17 -jar /tmp/HelloWorld.jar
```

`jar17` 通过原版 `JAVA_HOME/bin/jar` 创建默认压缩的 JAR，使用 `--main-class` 写入
manifest 的 `Main-Class` 入口。JVM 参数仍通过 `-J` 传递，运行配置与 `javac17` 相同。
参见 [Java 17 jar 文档](https://docs.oracle.com/en/java/javase/17/docs/specs/man/jar.html)。

`javac17` 执行未经修改的 `JAVA_HOME/bin/javac`，通过 `-J` 传入同一套 JVM 参数，
编译器自身及生成 class 的执行均使用默认 mixed mode。参见
[Java 17 javac 文档](https://docs.oracle.com/en/java/javase/17/docs/specs/man/javac.html)。

HelloWorld 的源码和 class 安装在 `/apps/java`。打包时用已校验的同一份 JDK 在构建主机上
编译 class；客体测试在 XJ380 内启动 JVM 执行它，主机 Java 的输出不计入运行验收。
启用 `--javac-probe` 后，测试改为在客体内将源码编译到启动前为空的
`/users/runtimeprobe/javac-out`；未启用 `--jar-probe` 时，以该目录作为后续运行的完整 classpath。
安装清单为 `/system/licenses/jdk17/MANIFEST.json`，包括 JDK、兼容库、启动脚本和示例的哈希。

## 系统内 Java 回归

在兼容终端运行：

```sh
jdk17-regression /tmp/java17-regression-01
```

入口使用 `/apps/java/regression` 中安装的源码，依次执行依赖库编译、依赖 JAR 打包、
主程序多文件编译、可执行 JAR 打包及 `java17 -jar` 执行。主程序通过 manifest 中的
`Class-Path: dependency.jar` 加载独立依赖；依赖类不会合并进主程序 JAR。
镜像仅安装这套回归的源码和资源，回归 class 与两个 JAR 均在运行系统中生成。

输出目录必须为空且不能为符号链接；每次运行换一个目录即可保留先前证据。
目录中保存两个 JAR、全部 class、每一步的日志和退出状态，以及文件测试产物。
成功时输出六条 `CASE_PASS` 和 `JAVA_REGRESSION_PASS cases=6`，失败时返回非零，保留错误堆栈。

| 测试项 | 检查内容 |
| --- | --- |
| `packages` | 多文件与跨 package 调用、UTF-8 源码字符串 |
| `dependency_jar` | manifest 依赖解析、独立 JAR 类来源、压缩资源读取 |
| `threads` | 四个线程的同步计数、ThreadLocal、CountDownLatch、wait/notifyAll、中断、join、未捕获异常回调 |
| `exceptions` | 除零、空指针、数组越界、cause、suppressed、try-with-resources、finally、堆栈 |
| `files` | 中文路径、UTF-8 读写与追加、跨页 FileChannel 定位写入与截断、force、复制/移动、目录遍历、删除与 errno 翻译 |
| `reflection` | 按名称加载类、私有构造器及字段、方法调用、InvocationTargetException |

入口的后续参数传给最终的 `java17`，例如 `jdk17-regression /tmp/java17-int -Xint`。
默认执行保持 JIT 开启。文件回归检查关闭后重新读取的内容；没有验证断电持久性或共享文件映射。
线程等待和 join 有超时，工作线程失败会传回主线程；这些限制仅属于测试程序。
汇总日志通过普通的外部 `cat` 输出。内核为 `dup` / `fork` 得到的描述符保留共享的
open file description，父 shell 和子进程交替写入重定向日志时继续使用同一个文件偏移。
主机同时检查汇总日志中的步骤顺序和全部用例，不能仅凭独立用例日志或退出码
将残缺的报告判为通过。

共享状态包括文件偏移和 `F_SETFL` 状态标志，`FD_CLOEXEC` 仍属于单个描述符；
对同一路径分别 `open` 不会共享偏移。常规读写、向量读写、目录遍历及定位操作按共享描述
协调游标，双文件复制同时取得两个游标；`pread` / `pwrite` 使用显式偏移且不推进共享游标。
fork 在调度门外准备文件表快照并保留句柄身份，关闭、复用 FD 或分配失败不会留下悬空引用。
公开的 `fd_file_handle` 布局保持不变。语义参见
[dup](https://man7.org/linux/man-pages/man2/dup.2.html)、
[fork](https://man7.org/linux/man-pages/man2/fork.2.html) 和
[pread/pwrite](https://man7.org/linux/man-pages/man2/pread.2.html)。

## 网络、子进程与 JAR 服务

`/apps/java/service` 只安装源码，`jdk17-service-regression` 在客体内调用原版
`javac` 和 `jar` 编译打包。用宿主机验收器提供独立 DNS、TCP、HTTP、HTTPS 对端：

```sh
python3 tests/run_java_service_qemu.py --artifact-dir out/jdk17/service-4cpu \
    --cpus 4 --qemu /path/to/qemu-10.2.4/qemu-system-x86_64 --gui-regression
```

换用独立目录和 `--cpus 1` 复验单核。八项用例覆盖环境变量和工作目录、双向管道、
文件重定向及 pipeline、超时与 SIGTERM/SIGKILL 回收、真实 DNS/TCP、HTTP 客户端、
TLS 证书和主机名验证，以及独立默认 JIT JVM 的 `java -jar` HTTP 服务。对端校验运行时
随机 token、并发请求及大 UTF-8 请求体；不向镜像预装服务 class、JAR 或结果。

本轮补齐 pipe FIONREAD 的安全输出拷贝；复用现有 eventfd 和 epoll 实现。定时器现在也会
在安全返回原用户任务时投递信号，使纯用户态忙循环能收到终止请求。跨任务切换仍使用
旧内核栈时推迟到下一次时钟中断；不在切换窗口调用用户拷贝或进程退出。原生异步信号
探针验证通用寄存器、x87、MXCSR、XMM0–15 恢复，保留既有调度和寄存器布局。

## Maven 真实项目

可选 Maven 为原版 **Apache Maven 3.10.1**。`resources/maven17/runtime.lock.json`
固定官方发行包的 SHA-256 和 SHA-512；完整保留 LICENSE、NOTICE 和每个组件的许可文件。
`resources/maven17/SOURCE.md` 记录组件来源，Maven 及其 Java 依赖均不链接进内核或 XAPI。

```sh
python3 tools/jdk_runtime.py fetch
python3 tools/maven_runtime.py fetch
IMAGE_MAVEN17=1 VDISK_IMAGE=out/XJ380-jdk17-maven.img \
    VDISK_ROOT=/tmp/xj380-maven-root ./ninja -f build.ninja vdisk
```

`IMAGE_MAVEN17=1` 同时启用上述 JDK。缓存为 `Bf/maven-cache`，可用 `MAVEN_CACHEDIR`
指定。`mvn17` 通过独立启动脚本设置同一显式 JDK profile，利用 `JDK_JAVA_OPTIONS`
让 Surefire 等后续 JVM 也保留兼容参数和默认 JIT；上游 Maven 和 JDK 文件保持不变。
Maven 入口还显式设置 `-Djava.security.egd=file:/dev/urandom`，使用系统已有的安全随机设备。
XJ380 尚未提供 `/dev/random`，JDK 的默认选择会退回成本很高的线程熵采样。
`/dev/urandom` 使用已初始化的 RDSEED、virtio-rng 或 RDRAND 熵源和独立 ChaCha20 生成器，
没有安全熵源时返回错误。JUnit 同时检查独立测试 JVM 选择原版 JDK 的 `NativePRNG` 并能读取随机字节。


镜像中的 `/apps/java/ledger-service` 是多文件 HTTP JSON 持久化服务的源码项目，固定
Gson 2.15.0、JUnit 6.1.3 及各 Maven 插件版本。可复制到自己的用户目录后执行：

```sh
cp -r /apps/java/ledger-service ~/ledger-service
cd ~/ledger-service
mvn17 --batch-mode --strict-checksums clean verify
java17 -jar target/ledger-service-1.0.0.jar 18080 ./data local-demo
```

运行库由 Maven 放在 `target/lib`，JAR manifest 包含对应 Class-Path；保留该目录。
使用 `X-Probe: local-demo` 请求头访问 GET `/health`、GET/POST `/entries`；记录包含
`name` 和正整数 `amount`。POST `/shutdown` 正常停止，再次启动会读取原数据。

自动验收在每次全新开机内完成：空依赖缓存的 HTTPS `clean verify`、独立 Surefire JVM 的
九项 JUnit 测试、离线 `clean verify`、两次构建的 JAR 字节一致、三次默认 JIT 服务启停，
以及 72 条并发写入记录的落盘和重载。Surefire 保留默认的完整系统属性表及 30 秒退出确认期限，
继续在独立 fork JVM 中运行测试。
检查父 JVM 的 FD、线程回收、每轮已安装的 JIT
机器码和服务运行期间的桌面操作。
Linux `mkdir` / `mkdirat` 只创建最终一层，缺失父目录返回 `ENOENT`，原生递归接口继续保留。
同一父目录、同一名称的创建会等待 reserve、后端写入、发布全部结束，再返回稳定的结果；
私有分段互斥不改变 vnode ABI，也不在子节点自旋锁内等待或调用文件系统。
`tests/run_java_mkdir_qemu.py` 用原版 JDK 验证缺失父目录及四线程 80 条共享父路径创建；
主机交错回归同时检查隐藏节点、同名等待、其他路径继续前进和失败回滚。

POSIX 实时时钟从一次 CMOS UTC 采样建立纪元，之后用 HPET 的连续增量推进；
原生桌面的时区显示偏移不改变时间戳。原先直接拼接 CMOS 秒与 HPET 的亚秒余数，
会使 `System.currentTimeMillis()` 周期性倒退，JUnit 也可能记录负耗时。
`JavaClockProbe` 在四个线程内检查两个 Java 时钟，Maven 验收同时拒绝负的 JUnit 耗时。
`tests/run_java_pipe_qemu.py` 另外覆盖三轮 ProcessBuilder 双向握手、stderr、EOF、
跨越管道缓冲区大小的数据和小块文件写入。
同一回归还连续启动四个带十二条活跃 park 线程的子 JVM，检查 `System.exit`、
父进程 `waitFor` 和输出 EOF 均能完成。其中两轮由另一条线程请求退出，主线程
持续定位写入并刷新同一个 64 KiB 文件，覆盖退出时仍持有文件和 DMA 资源的情况。
成功 `exec` 在用户栈和标准流准备完毕、切换到用户态之前显式完成 syscall 边界；
该路径不会返回 C++ dispatcher，依靠析构函数会使边界计数逐次累积，阻止后续
受保护退出完成。失败的 `exec` 保留普通返回路径的清理。
Futex 等待在任务终止时先移除等待节点，
再交出终止栈；syscall 等待期间允许定时器中断，避免阻塞退出进程的描述符回收。

共享文件偏移的等待者在收到终止请求时会退出等待，并释放其 FD 操作引用，
使父进程和子进程的退出回收能够继续。`tests/test_fd_lifetime.py` 覆盖等待期间
发布 `DEATH`、`OUT` 和 `kernel_exit_pending` 的确定性交错。

CPU 身份查询在 MADT 扫描及 CPU 启动全部完成后，只有固件拓扑与已启动拓扑均为唯一 BSP、
且其调度队列已就绪时，才缓存该唯一 CPU 的描述符，避免单核内核路径反复执行 CPUID。
AP 启动过程中暂时出现的 `cpu_count == 1` 不会启用缓存；较大的固件拓扑即使 AP 启动失败，
也继续使用原有完整身份查询和硬件回退。该缓存不依赖用户 GSBASE，也不改变汇编入口 ABI。

Linux `socket` 创建也进入既有的可抢占 syscall I/O 边界，在用户寄存器、FPU 和 FSBASE
保存完成后允许定时器中断，返回前恢复入口 IRQ 状态。未就绪的网络提供者会在 TCP/IP 锁外
睡眠，并按整个等待的 10 秒期限重查；调度延迟不会再逐轮累加为更长的忙等。
这覆盖了无网卡时 NIO 原生库初始化尝试创建套接字的路径。`tests/test_file_io_scope.py`
执行两套生产分发器和 `sys_socket`，`tests/test_socket_readiness.py` 执行实际就绪等待函数。

Linux `poll` 的零超时查询立即返回；空描述符集合仍按超时或信号等待，所有负超时
均表示无限等待。仅支持回调查询的描述符按至多 1 ms 的间隔睡眠后重新检查，
避免持续让出 CPU 后又立即重新入队。等待期间不保留 FD 或 VFS 指针。
ext4 和 JBD2 的 CRC32C 使用由原有多项式在编译期生成的只读查表，保留任意种子、
分段校验和无最终补码的磁盘格式约定；未省略校验、事务写入或刷新。
同步写入成功后，ext4 将完整对齐块的副本留在既有读取缓存中，避免后续校验重新读取
刚写入的内容；重建卷视图时继续使用已验证的固定块大小。每次尝试写入前仍先使旧缓存
失效，短写或失败不会填充缓存，写入或刷新失败仍使整个会话停止。事务校验、六次日志
提交屏障和恢复顺序保持不变。回归同时检查连续 100 次小写入无需设备读取、缓存拥有
数据副本，以及短写、读取失败、刷新失败和断电恢复。完整 Maven 验收仍拒绝含
`BYE_ACK` 超时的日志，即使 Maven 返回零或 JUnit 用例全部通过。

Maven 持有已删除的锁文件时，ext4 每次写入仍会验证完整的孤儿文件链。链内校验复用从
链头遍历取得的成员证明，避免每个节点再次从链头搜索而产生平方开销；普通 inode 读取
继续独立检查成员身份，inode 校验和、分配位图、范围和链循环检查均保留。
`tests/test_ext4_orphan_scaling.py` 检查持有 32/64 个已删除文件时的报告写入开销，
并在回收后用独立的 `e2fsck` 检查镜像；孤儿文件回归继续覆盖损坏输入和断点恢复。

资源基线在一次子进程和文件 I/O 预热后建立：原版 JDK 的 NIO 会延迟创建共享 `preCloseFD`。
主机 Linux 的同包对照也复现了这次初始化；每轮 FD 仍要求不增长，没有放宽回收阈值。


```sh
python3 tests/run_maven_qemu.py --artifact-dir out/jdk17/maven-4cpu \
    --cpus 4 --qemu /path/to/qemu-10.2.4/qemu-system-x86_64 --gui-regression
```

网络需要 CONNECT 代理时，给验收器显式传入 `--proxy-url http://10.0.2.2:7890`；它只为
临时测试账户生成 Maven settings，HTTPS 证书验证保持开启。普通用户按 Maven 的标准
`--settings` 方式配置自己的代理。主机编译或主机缓存不计入客体构建验收。

## 本轮单核与四核验收

同一份修复内核在 QEMU 10.2.4、TCG `thread=single`、分别 `-smp 1` 和 `-smp 4` 的环境中，
通过正常密码登录、生产桌面和 busyterm 完成以下系统内验收。CPU 数量与模拟器模式均保留在记录中；
本文较早的多线程 TCG 结果仍按各自环境解释。

| 项目 | 单核 | 四核 |
| --- | --- | --- |
| java / javac / jar | 通过，HelloWorld 与六项功能回归均完成，实际生成 C1/C2 机器码 | 同样通过 |
| 网络与子进程服务 | 八项通过，含重定向流水线、超时回收、DNS/TCP、HTTP、TLS | 同样通过 |
| 管道与退出 | 三轮各 160 次握手、4096 次小写入、四轮活跃线程 JVM 退出通过 | 同样通过 |
| Maven | 空缓存在线与离线各九项测试通过，三次 JIT 服务启停和数据重载通过 | 同样通过 |

两轮 Maven 均下载 102 个 JAR，在线、离线以及跨 CPU 配置的产物 SHA-256 一致。
每轮服务保存并重新加载 72 条记录，FD 和线程数量不增长；服务及功能回归均记录实际安装的
C1/C2 机器码。完整 stdout/stderr、Surefire 报告和退出 dump 均参与判定，不能仅以用例数或
Maven 零退出码判定通过。

主流程后另外在单核、四核恢复完整 Surefire 系统属性表，分别验证九项测试和 53 项属性，
均为 `BUILD SUCCESS` 且没有 `BYE_ACK` 或退出 dump；示例现已移除精简报告设置。
这项对照使用已下载的依赖，前述两轮冷构建的原始输入和记录各自保留。

本轮完整构建、FD/syscall/套接字确定性交错回归，以及 ext4 损坏输入和 1708 个断点状态检查通过。
持有 32/64 个已删除文件时，1 KiB 块的报告写入读取缓存请求从 `1963 / 6753` 降至
`443 / 827`；4 KiB 块从 `1981 / 6407` 降至 `461 / 933`。该计数包括缓存命中，
不表示物理磁盘 I/O 次数。回收后的镜像另由 `e2fsck` 检查。

证据位于 `out/jdk17/fd-exit-final-20261120/candidate03-*`，构建、独立提交索引和汇总记录位于
`out/jdk17/fd-exit-final-20261120/candidate03/`。验收内核 SHA-256 为
`351252910c643ad5234dd32141a349a8a56c63458693e9de647c022f4c8c411e`。
此前冷构建的 BYE_ACK、下载截断记录，以及本轮尚未启动客体时的宿主临时盘不足记录保留，均不计入通过结果。
已通过实例导出的文件逐个校验哈希后，才清理其自有临时镜像；不同会话的文件保持原样。

## 显式兼容配置及边界

`/usr/bin/java17` 显式加载 `/usr/lib/jvm/jdk-17/xj380/libxj380jdk17.so`，随后执行
未经修改的 `/usr/lib/jvm/jdk-17/bin/java`。它不再传入 `-Xint`，使用 HotSpot 默认 mixed mode、
Serial GC 和 16–128 MiB 堆，
关闭 CDS、性能数据、压缩对象/类指针、容器探测，并启用 headless 模式。
这些是当前已验收的运行参数，不代表其他配置已获得验证。需要解释器回归时可显式执行
`java17 -Xint -version` 或 `java17 -Xint -cp /apps/java HelloWorld`。

三个入口都显式设置 `LC_ALL=C.UTF-8`。基础运行时保留同一个已锁定 glibc 包中的
`/usr/lib/locale/C.utf8` 数据，并将其纳入终端运行时文件清单的哈希校验。
JDK 17 的本地文件名编码来自 libc locale；缺少这些数据时会退回 ASCII，导致 javac
扫描中文桌面快捷方式时报 `InvalidPathException`。此修复保留普通的默认 classpath 行为。

当前 ext4 不支持通用 `MAP_SHARED`。JDK 的 libjimage 对 `lib/modules` 使用只读共享映射，
因此兼容库在内核返回 `EOPNOTSUPP` 时，仅对以下请求改用 `MAP_PRIVATE`：

- FD 的实际路径精确等于 `/usr/lib/jvm/jdk-17/lib/modules`。
- 权限精确为 `PROT_READ`，文件偏移为零，且为文件共享映射。

模块镜像在 JVM 生命周期中必须保持不变。其他文件、可写映射、匿名映射及非零偏移不会回退；
本适配没有提供共享映射一致性或写回功能。不要在全局 `ld.so.preload` 或系统环境中启用此库。
直接执行原版 `JAVA_HOME/bin/java` 时，需要自行显式设置同一兼容库和参数。

验收范围包括默认 mixed mode 的版本查询、客体内 javac 编译、jar 创建可执行 JAR，
以及多文件、独立依赖 JAR、线程、异常、文件和反射回归的 C1/C2 编译与执行。
其他 GC、AWT/Swing、JNI、网络框架、向量化和长期多线程负载需要分别扩展验收。
用户程序没有设置单实例或启动频率限制。

本轮回归修复了以下兼容问题：

- 唤醒函数在目标线程仍为 RUNNING 时提前返回，会与等待状态的发布竞争而丢失通知。
  现在先取得目标队列锁，再检查 WAIT；确定性交错测试也能使旧实现稳定失败。
- Linux ABI 的 `uname` 现在返回 `Linux` / `3.2.0-xj380`，让镜像中要求 Linux 3.2 的静态 glibc
  工具通过启动版本检查。此值是兼容身份，原生调用仍返回产品版本，不代表全部 Linux 3.2 接口已实现。
- Linux `mkdir` / `mkdirat` 对元数据可访问的已有路径返回 `EEXIST`，让 `mkdir -p` 能遍历已有根目录。
  新建路径继续接受原有权限检查，原生递归 VFS 接口保留原行为。
- 信号返回需要恢复独立的 RCX/R11，`SYSRET` 会将它们用于返回地址和标志而覆盖原值。
  现在按保存的寄存器状态选择完整 `IRET` 返回，复用现有寄存器帧，检查用户段并清理特权标志。
  相关架构约束参见 [Linux x86 syscall 返回检查](https://github.com/torvalds/linux/blob/master/arch/x86/entry/syscall_64.c)。

修复前，同一多文件源码在解释器、仅 C1 编译模式下通过，在默认 mixed mode 下触发 javac 内部
`HashMap.getNode` 空指针异常。独立的无 libc 汇编探针也能在旧内核中复现信号返回的寄存器损坏。
生产入口继续使用默认 mixed mode；解释器和 C1 配置仅用于故障对照。

## 回归

```sh
python3 -m unittest discover -s tests -p test_fd_lifetime.py -v
python3 -m unittest discover -s tests -p test_fd_offsets.py -v
python3 -m unittest discover -s tests -p test_file_io_scope.py -v
python3 -m unittest discover -s tests -p test_socket_readiness.py -v
python3 -m unittest discover -s tests -p test_ext4_orphan_scaling.py -v
python3 -m unittest discover -s tests -p test_native_ext4_orphan_delete.py -v
python3 -m unittest discover -s tests -p test_current_cpu_identity.py -v
python3 -m unittest discover -s tests -p test_vfs_readonly.py -v
python3 -m unittest discover -s tests -p test_procfs_lifetime.py -v
python3 -m unittest discover -s tests -p test_linux_abi.py -v
python3 -m unittest discover -s tests -p test_linux_mkdir.py -v
python3 -m unittest discover -s tests -p test_jdk_runtime.py -v
python3 -m unittest discover -s tests -p test_jdk_qemu.py -v
python3 -m unittest discover -s tests -p test_jdk_regression.py -v
python3 -m unittest discover -s tests -p test_thread_preparation.py -v
python3 -m unittest discover -s tests -p test_scheduler_sleep_wake.py -v
python3 tests/run_jdk_qemu.py --artifact-dir /tmp/xj380-jdk17-smoke --cpus 4 \
    --execution-mode mixed --jar-probe --jit-probe --gui-regression --timeout 900
python3 tests/run_jdk_qemu.py --artifact-dir /tmp/xj380-java-regression --cpus 4 \
    --qemu /path/to/qemu-10.2.4/build/qemu-system-x86_64 \
    --tcg-thread multi --regression-probe --jit-probe --gui-regression
```

客体测试通过生产登录、桌面和 busyterm 启动 Java，使用独立 ext4 镜像；不会覆盖共享
`XJ380.img` 或 `serial.log`。结束后读取客体产生的版本输出、HelloWorld 输出和退出状态，
并保留 `result.json`、串口日志、截图及镜像。`--cpus 1` 可用于单核复核。
`--execution-mode int` 可复核解释器配置；`--jit-probe` 仅接受 mixed mode。
`--javac-probe` 同时检查 javac 版本、UTF-8 文件名编码、编译退出码，以及客体生成的 class
的 SHA-256 和 Java 17 格式（major 61）。输出目录中已有文件或为符号链接时，测试会在启动前拒绝。
`--jar-probe` 自动启用客体编译，再通过 `jar17` 将该 class 写入启动前为空的 `jar-out`。
普通执行和强制 JIT 执行均改用 `-jar`；读回 JAR 后验证 CRC、主 manifest 入口、内嵌 class
与客体编译产物一致，并检查没有外部 `Class-Path`。JAR 的入口和内容不由主机打包工具生成。
未指定 `--timeout` 时，普通测试、javac 测试和 JAR 测试的上限分别为 180、600 和 900 秒。
`--regression-probe` 的默认上限为 1800 秒；其构建输出在启动前为空。客体回归成功后，
主机读回核对各步骤状态、六项用例、两个 JAR 的 CRC、全部 class 与客体编译产物一致、
manifest 依赖关系，以及实际文件内容。配合 `--jit-probe`，还会从同一可执行 JAR 强制编译并
重跑整套回归，在独立数据目录执行文件测试，并要求 `RegressionMain.main` 的 C1/C2 机器码记录。
强制编译仅选择 `xj380.regression.*` 中的方法，避免无关 JDK 方法的编译开销。
此模式还运行 `tests/linux_signal_roundtrip.S` 生成的独立 Linux ELF，验证实际信号返回保留
RCX、R11、R12、RAX、算术标志及 XMM0/XMM15。这个探针在主机 Linux 上校验测试逻辑，
并在客体中重新验收；旧内核的反例保存在 `/tmp/xj380-jdk17-signal-before`。

`--regression-probe` 也会运行 `tests/linux_fd_offsets.c` 生成的独立、无 libc 的 Linux ELF。
六项测试覆盖 dup 家族和 fcntl、独立 open、定位 I/O、fork/exec 标准输出与错误重定向、
三个进程并发写入和父子共享读取。并发测试不用 `O_APPEND`，逐条核对 300 条定长记录，
不要求进程间的固定顺序。另以普通 Bash 和外部 `cat` 复现父子日志交替写入，
读回核对全部六行内容；任一记录丢失、覆盖、撕裂或重复均不能通过。

`--qemu` 指定系统模拟器，`--tcg-thread` 指定 TCG 主机线程模式；默认值为 PATH 中的
`qemu-system-x86_64` 和 `multi`，实际版本、线程模式及完整启动命令均保存在证据中。
修复信号返回后，QEMU 6.2.0 四核多线程 TCG 仍曾在 javac 的 C1 方法入口执行出混合的新旧
机器码。独立的并发机器码更新探针在相同内核上也失败，在主机 Linux、QEMU 6.2 用户态模拟
以及 QEMU 10.2.4 四核系统模拟中通过；后者累计执行约 58 亿次。这个对照将最终四核验收环境
限定为 QEMU 10.2.4 多线程 TCG，没有用关闭 C2 或串行模拟替代。QEMU 10.2.4 作为独立主机
工具构建，源码来自 [QEMU 官方下载](https://www.qemu.org/download/)，没有链接或安装进客体。
这些结果没有验证 KVM 或实机，也不推断其他模拟器版本必然通过。

`--jit-probe` 额外以 `-Xcomp -Xbatch` 同步编译并执行 `HelloWorld.main`，用
`-XX:+LogCompilation` 保存 XML。验收同时要求示例输出正确、退出码为零，以及带有实际入口
地址和代码大小的 `nmethod` 记录。仅排队、编译失败、其他方法或未闭合日志均不能作为通过依据。
这些选项仅用于测试，不会进入默认启动脚本。选项格式参见
[Java 17 命令文档](https://docs.oracle.com/en/java/javase/17/docs/specs/man/java.html)。

旧探针使用 `PrintCompilation`，会输出大量被排除的方法；单核 TCG 下曾因逐行磁盘日志超时。
当前探针使用 XML 记录并保留原始输出，减少日志 I/O，未改变编译或执行条件。

## 共享文件偏移修复与 Java 复验（2026-11-16）

隔离构建以父仓库 `50db67f0`、内核子模块 `b5257b0` 的已提交 USB 安装器基线为基础，
加入共享描述状态、fork 快照和 I/O 修复提交 `f026301`。未纳入其他任务尚未提交的改动。
同一份内核、JDK 和入口通过正常登录、桌面及 busyterm 验收：

| 配置 | QEMU | 文件偏移与日志 | Java 默认 mixed mode | 强制 JIT | Java 退出后的 GUI |
| --- | --- | --- | --- | --- | --- |
| 1 核 | 6.2.0，多线程 TCG | 6/6，300 条记录，日志完整 | 6/6，退出码 0 | 6/6，主方法 C1/C2 | 未扩展 |
| 4 核 | 10.2.4，多线程 TCG | 6/6，300 条记录，日志完整 | 6/6，退出码 0 | 6/6，主方法 C1/C2 | 第二终端、控制中心正常 |

每轮从空目录在系统内编译依赖和主程序、打包两个 JAR，再执行六项 Java 回归；
主机独立读回 class、JAR、文本与二进制文件和编译 XML。默认执行保留 JIT，
汇总日志恢复普通 `cat`，未用追加模式或父子串行写日志的适配绕开共享偏移问题。
同一探针在旧内核的 dup 用例失败，普通 shell 重定向也出现开头内容被覆盖；
反例与修复后的原始日志均保留。

初始全量构建 830/830、两次更新已提交 USB 基线后的增量构建 21/21、12/12，
以及 48 项相关主机测试通过。
主机生命周期测试另覆盖 fork 分配失败回滚、关闭与 FD 复用、并发游标、反向双文件复制、
部分复制失败，以及操作中止后的回收；使用 ASan/UBSan 检查内存与未定义行为。
活动游标的持有线程被强制终止时，该共享描述后续游标操作返回 `EIO`，避免猜测部分写入的位置；
详细锁和生命周期约束见 `OpenXJ380/docs/SCHEDULER_AND_LOCKING.md`。

交付镜像为 `out/XJ380-jdk17-fd-offset.img`（962 MiB），不包含测试账户或预编译回归 JAR。
读回核对 GPT/引导绑定、JDK 与终端清单、locale 和回归源码，内核及运行配置与客体验收一致。
汇总为 `out/jdk17/fd-offset-acceptance.json`，镜像校验为 `out/jdk17/fd-offset-image.json`；
客体产物、日志、XML 和桌面截图保存在 `out/jdk17/fd-offset-{1,4}cpu`，
旧内核反例及主机检查日志保存在 `out/jdk17/fd-offset-diagnostics`。
原始测试镜像与记录位于 `/tmp/xj380-fd-offset-{1,4}cpu`。

本次覆盖共享描述的文件游标和所列 Java 用例；未扩展到实机、KVM、其他 GC、长期压力、
不同 open 之间的原子追加或通用共享映射。四核模拟器要求和显式模块映射适配仍如上文。

## Java 功能回归阶段记录（2026-11-16，共享偏移修复前）

隔离构建更新到父仓库 `2595452c` 和内核子模块 `3a91d38` 的已提交安装器基线，
再加入本轮内核修复 `0f5378b`；未纳入其他任务尚未提交的改动。
经过正常密码登录、桌面和原版 busyterm，使用同一份内核、JDK 与兼容入口完成验收：

| 配置 | QEMU | 默认 mixed mode | 强制 C1/C2 执行 | Java 退出后的 GUI |
| --- | --- | --- | --- | --- |
| 1 核 | 6.2.0，多线程 TCG | 6/6，退出码 0 | 6/6，82 条方法记录 | 未扩展 |
| 4 核 | 10.2.4，多线程 TCG | 6/6，退出码 0 | 6/6，85 条方法记录 | 第二终端、控制中心正常 |

每轮从空输出目录现场编译依赖库及六个主程序源码，生成独立 `dependency.jar` 和
可执行 `regression.jar`。读回检查依赖 class、九个主程序 class、两个压缩 JAR 的 CRC、
manifest 依赖关系及实际中文文本和二进制文件；强制编译运行的文件也从磁盘独立复核。
`RegressionMain.main` 均有非零入口的 C1、C2 记录，六项用例和有序汇总日志完整通过。
无 libc 的 Linux 信号寄存器探针在两种 CPU 配置下均退出 0。

初始全量构建 830/830、合并最新已提交基线后的增量构建 50/50、21 项 JDK 主机检查，
以及 11 项 Linux ABI、mkdir、调度、线程准备和 GUI 作用域检查通过。
交付镜像 `out/XJ380-jdk17-regression.img` 为 962 MiB，不包含测试账户；
镜像读回验证了 GPT/引导绑定、完整 JDK 和终端清单、locale、回归源码，且内核及配置哈希
与两轮实际客体记录一致。

最终汇总为 `out/jdk17/regression-acceptance.json`，镜像清单为
`out/jdk17/regression-image.json`；全部客体 class/JAR、原始日志、编译 XML 和桌面截图保存在
`out/jdk17/regression-{1,4}cpu`。原始镜像和记录位于
`/tmp/xj380-jdk17-regression-final-{1,4}cpu`。修复前的信号、编译模式对照、旧模拟器机器码
更新失败、汇总日志覆盖，以及登录/静默启动重试保存在 `out/jdk17/regression-diagnostics`。
测试启动脚本增加可见开始消息并等待登录框和实际焦点事件；未替换终端或桌面 ELF。

该阶段未覆盖通用跨进程文件偏移共享，曾使用 Bash 内建日志输出适配；
后续共享偏移修复和普通 `cat` 复验见上一节。其他 GC、网络/构建工具、长期压力和实机仍需扩展。

## 客体 JAR 阶段记录（2026-11-16）

在 `/tmp/xj380-jdk17-jar-clean`，以父仓库 `d00a2547` 和内核子模块 `90e0da9`
为基线完成隔离全量构建。本轮增加 `jar17` 入口和 JAR 验收流程，无新增内核或兼容库修改。
测试通过正常登录和 busyterm，依次在系统内编译源码、创建带 `Main-Class: HelloWorld`
的默认压缩 JAR，再以开启 JIT 的 `java17 -jar` 运行：

| 配置 | javac 与 jar | 普通 `-jar` 执行 | 从 JAR 加载的主方法 JIT 证据 | 桌面回归 |
| --- | --- | --- | --- | --- |
| 单核 | 17.0.21，编译、打包退出码均为 0 | mixed mode，输出正确，退出码 0 | C1 level 3、C2 level 4，退出码 0 | 未扩展 |
| 四核 | 17.0.21，编译、打包退出码均为 0 | mixed mode，输出正确，退出码 0 | C1 level 3、C2 level 4，退出码 0 | 第二个终端和控制中心正常 |

两轮的 `javac-out` 和 `jar-out` 均在启动前为空。读回 JAR 的 CRC 正常，manifest 主节的
入口为 `HelloWorld`，没有外部 `Class-Path`；内嵌 class 使用 DEFLATE 压缩，与各自客体
现场编译的 major 61 class 逐字节一致。普通与强制 JIT 执行均使用 `-jar`，输出均为
`HelloWorld on XJ380`。普通执行没有传入 `-Xint` 或强制编译参数。

全量构建（830/830）与 15 项 JDK 安装、适配和验收证据回归通过。
原始成功记录位于 `/tmp/xj380-jdk17-jar-{1,4}cpu`；汇总与保留的 JAR、class、编译 XML、
串口日志和截图位于 `out/jdk17/jar-acceptance.json` 与 `out/jdk17/jar-{1,4}cpu`。
交付镜像为 `out/XJ380-jdk17-jar.img`（962 MiB），读回校验为 `out/jdk17/jar-image.json`。
镜像的 GPT、启动绑定、JDK/终端运行时文件清单均通过校验；内核、兼容库及三个入口脚本
与两轮验收一致，镜像不包含测试专用账户。

本阶段验证可执行 JAR 的创建和运行，未扩展到签名、多版本 JAR、Maven/Gradle 或性能测量。

## 客体 javac 阶段记录（2026-11-16）

在 `/tmp/xj380-jdk17-javac-clean`，以父仓库 `8933b3a0` 和内核子模块 `90e0da9`
为基线完成隔离全量构建。本轮增加 javac 入口和 UTF-8 运行时数据，无新增内核修改。
测试通过正常登录和 busyterm，从保留中文快捷方式的桌面目录编译：

| 配置 | javac 版本与源码编译 | 新 class 的普通执行 | 新 class 的 JIT 证据 | 桌面回归 |
| --- | --- | --- | --- | --- |
| 单核 | 17.0.21，退出码 0 | mixed mode，输出正确，退出码 0 | C1 level 3、C2 level 4，退出码 0 | 未扩展 |
| 四核 | 17.0.21，退出码 0 | mixed mode，输出正确，退出码 0 | C1 level 3、C2 level 4，退出码 0 | 第二个终端和控制中心正常 |

两轮的 `/users/runtimeprobe/javac-out` 均在启动前为空；生成的 class 为 major 61，
SHA-256 为 `1414c30b540953b4d58fd006fa6f2067dc6441510a7c406b1c9a10ee2c32d27f`。
编译器报告的本地文件名编码为 `UTF-8`；普通执行和强制 JIT 执行均输出 `HelloWorld on XJ380`。
11 项 JDK 验收回归、22 项终端运行时回归及 Linux ABI 的 ASan/UBSan 回归通过。

原始成功记录位于 `/tmp/xj380-jdk17-javac-final-1cpu` 和
`/tmp/xj380-jdk17-javac-diagnostic-4cpu`。汇总、原始 class 和编译 XML 位于
`out/jdk17/javac-acceptance.json` 与 `out/jdk17/javac-{1,4}cpu`。
交付镜像为 `out/XJ380-jdk17-javac.img`（962 MiB），读回校验为 `out/jdk17/javac-image.json`。

首次测试因 locale 数据遗漏而编译失败；补齐后，早期 360 秒的 TCG 时间窗口曾超时。
最终使用 600 秒上限完成验收，并保留先前失败/超时记录。此结果验证编译与执行正确性，
未测试编译速度、大型工程、注解处理器或构建工具。

## JIT 阶段记录（2026-11-16）

在独立工作区 `/tmp/xj380-jdk17-jit-clean`，以父仓库 `24108e2e`、内核子模块 `b09b1d3`
加上本轮启动配置和测试修改完成全量构建。该构建不包含原工作区仍在开发中的 NTFS/WSOD 改动。
随后使用同一份新构建的内核和未修改的 Temurin JDK，通过正常登录、桌面和 busyterm 验收：

| 配置 | 版本查询 | 普通 HelloWorld | 强制编译后的 HelloWorld | 桌面回归 |
| --- | --- | --- | --- | --- |
| 单核 | mixed mode，退出码 0 | 正常，退出码 0 | C1 level 3、C2 level 4，退出码 0 | 未扩展 |
| 四核 | mixed mode，退出码 0 | 正常，退出码 0 | C1 level 3、C2 level 4，退出码 0 | 第二个终端和控制中心正常 |

XML 记录的 C1 方法代码为 1032 字节，C2 为 512 字节，均带有非零机器码入口。
编译后的程序输出同样为 `HelloWorld on XJ380`。普通命令未传入 `-Xint`、`-Xcomp` 或
`-Xmixed`，保留 JVM 默认编译策略；强制编译选项只用于单独的证据采集。

原始记录位于 `/tmp/xj380-jdk17-jit-clean-1cpu` 和 `/tmp/xj380-jdk17-jit-clean-4cpu`。
可交付镜像为 `out/XJ380-jdk17-jit.img`（834 MiB），由相同的隔离构建生成；
验收汇总位于 `out/jdk17/jit-acceptance.json`，镜像读回与哈希记录位于 `out/jdk17/jit-image.json`。
8 项 JDK 安装/适配/编译证据测试及 Linux ABI 的 ASan/UBSan 回归通过。
该结果未测量 JIT 加速比，也不代表已覆盖复杂应用、其他 GC 或完整 Linux 兼容性。

## 解释器阶段记录（2026-11-16）

QEMU TCG、2 GiB 内存、ext4 系统分区，经过正常密码登录和 busyterm，以显式 `-Xint`
配置启动原版 JVM：

| 配置 | `java17 -version` | HelloWorld | Java 退出后的桌面回归 |
| --- | --- | --- | --- |
| 单核 | 17.0.21+9，退出码 0 | `HelloWorld on XJ380`，退出码 0 | 未单独扩展 |
| 四核 | 17.0.21+9，退出码 0 | `HelloWorld on XJ380`，退出码 0 | 第二个终端、控制中心均正常 |

两轮使用相同内核及兼容库；结果从客体磁盘读回。原始记录位于
`/tmp/xj380-jdk17-acceptance-1cpu` 和 `/tmp/xj380-jdk17-acceptance-4cpu`。
交付镜像为 `out/XJ380-jdk17.img`（962 MiB），不包含测试专用账户；验收汇总保存在
`out/jdk17/acceptance.json`，镜像哈希和读回校验保存在 `out/jdk17/image.json`。

全量 `ninja all`、Linux ABI 的 ASan/UBSan 并发测试、5 项 JDK 安装/适配测试、2 项线程
准备/退出测试及 22 项镜像测试通过。调度器休眠/唤醒、CPU 引用和进程退出生命周期回归也已通过。
`test_gen_ninja.py` 有 2 项既有启动画面源码断言失败：
`test_boot_splash_uses_xj380_logo_and_progress_bar` 与
`test_product_boot_splash_precedes_scheduler_and_graphics_takeover`。
它们期待的背景色/进度条坐标字面量在当前分支的 HEAD 中也已不匹配；本轮未改动这些启动画面实现。

本轮内核修复涉及 clone3 栈顶、futex 等待/唤醒和线程退出、Linux 信号帧/FPU 上下文及用户态
异常递交、getcpu 和 CPU affinity 返回值。原生 XAPI 的信号帧及 CPU 汇编布局保持原有 ABI。
