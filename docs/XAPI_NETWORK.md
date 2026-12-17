# XNet V1：XAPI 原生网络接口

包含 `xapi.h`，或按需包含 `xnet.h`、`xnet_dns.h`、`xnet_manager.h`、`xtls.h`、`xhttp.h`。
系统调用入口是 `XAPI_NET`（7503），封包定义在 `xnet_abi.h`。
用户态只使用公开函数；provider 回调和 lwIP 对象均不属于用户 ABI。

## 当前实现

- IPv4/IPv6 TCP 客户端、监听、接受连接、半关闭，以及 UDP 数据报。
- IPv6 链路本地地址、DAD、SLAAC、邻居发现、路由通告及默认路由；双栈和纯 IPv6 网络。
- 原生地址解析/格式化、数字作用域、IPv6 独立 socket 和本地回环。
- 进程/映像所属的独立句柄、版本化参数、部分收发、有界等待和一次性取消。
- 异步 A/AAAA 查询，当前返回一个 IPv4 或 IPv6 候选；结果不是完整 DNS 记录集，不提供 TTL。
- 单个逻辑接口（ID 1）、接口信息、地址/前缀、DNS、运行时配置和状态订阅。
- TCP NODELAY、默认 keepalive 开关、UDP 广播开关。调整 keepalive 时间参数
  当前返回 `-EOPNOTSUPP`；用户态组播订阅、raw socket、多接口选择尚未实现。
- 用户态 TLS 1.2/1.3 客户端：独立会话句柄、强制证书验证、部分收发、关闭通知、
  有界等待和取消，可承载 HTTP 以外的 TCP 应用协议。
- 流式 HTTP/HTTPS 1.0/1.1 客户端：二进制请求体、状态和重复响应头、Content-Length、
  chunked、关闭定界、有限重定向和响应大小限制。
- 默认逻辑接口的 IPv4/DNS 启动配置、双快照校验和回退、修订冲突检查、CS 授权保存与重载。

IPv6 静态地址/路由管理、DHCPv6、多接口持久策略、TLS 服务端、HTTP/2、WebSocket 和流式上传留待后续阶段。
现有 `xapi_httpGet` 和 POSIX 调用继续保留。新 API 与 POSIX 共享同一个 netserver/lwIP
后端，原有 `socket_provider_t` 布局不变；原生 provider 使用独立版本化注册入口。
通用内核服务位于 OpenXJ380，当前原生 provider 由父项目的 netserver 提供；
独立 OpenXJ380 的旧 netserver 尚不注册原生 provider，能力查询会如实返回不可用。
TLS/HTTP 实现与 Mbed TLS 构建集成目前属于父项目；同步公开头文件不代表独立
OpenXJ380 已经获得该可选用户态库。

## TCP 吞吐量测试

`./ninja out/netperf.elf` 构建原生测速程序。系统镜像将其安装到 `/apps/netperf/netperf.elf`。
先在宿主机运行对端，再在 XJ380 终端运行测试。

```sh
# 宿主机
python3 tools/netperf_server.py

# XJ380 客体，QEMU 用户态网络中 10.0.2.2 指向宿主机
/apps/netperf/netperf.elf 10.0.2.2 5209 16 3
```

每轮分别用一条 TCP 连接上传和下载各 16 MiB，共测三轮。两端均输出每次传输的字节数、
单调时钟耗时和 Mbps。上传由宿主机确认完整接收，下载由客体确认完整接收。
宿主机脚本默认监听回环地址，局域网对测可用 `--bind` 指定宿主机的测试地址。

比较网卡时使用相同 QEMU 配置，每次只接入一块网卡。对同一 `-netdev user,id=net0`，分别使用
`-device e1000,netdev=net0` 和 `-device virtio-net-pci,netdev=net0,disable-modern=on`。
测得的是该环境下的应用层吞吐量，QEMU 加速方式和网络后端会影响数值。

在支持 KVM 的 Linux 宿主机上，可以用 TAP 和 vhost-net 测试 virtio-net 的加速路径。
QEMU 参数使用 `-accel kvm`、`-netdev tap,id=net0,ifname=tap0,script=no,downscript=no,vhost=on`
以及 `-device virtio-net-pci,netdev=net0,disable-modern=on`。将来宾和 TAP 配置在同一测试网段，
用 `--bind` 让宿主机测速脚本监听 TAP 地址，再由来宾连接该地址。例如 TAP 地址为 `198.18.0.1`
时，运行 `/apps/netperf/netperf.elf 198.18.0.1 5209 128 3`，每个方向测试三次 128 MiB 传输。

本版 XNet 的单次 TCP I/O 上限为 256 KiB，测速程序根据 `xapi_NetGetCapabilities` 返回的
`max_transfer_bytes` 调整请求大小。记录测速结果时一并记录虚拟 CPU 数、加速方式和网络后端。

## IPv6 网络行为

`XNET_CAP_IPV6` 表示后端支持 IPv6 传输。将 Open 描述符的 family 设为 `XNET_IPV6`，
其余连接、监听、收发、等待和取消接口与 IPv4 相同；不需要另一套 socket 函数。
IPv6 socket 只接受 IPv6 地址，不隐式接收 IPv4；IPv4-mapped IPv6 地址返回
`-EAFNOSUPPORT`。`::1` 支持本地回环，绑定 `::` 表示监听所有本地 IPv6 地址。

系统自动生成链路本地地址，通过 DAD 后才枚举为有效地址；从 RA 的 /64 前缀生成
SLAAC 地址，并学习默认路由。地址枚举包含 IPv4、IPv6 链路本地和 SLAAC 地址，
最多 `XNET_MAX_INTERFACE_ADDRESSES` 项，不应假定结果只有一个。已弃用但仍有效的
IPv6 地址仍会枚举；失效或 DAD 未通过的地址不会枚举。

| InterfaceInfo 标志 | 含义 |
| --- | --- |
| ADDRESS_READY / IPV4_ADDRESS_READY | 原有 IPv4 地址就绪语义 |
| IPV6_ADDRESS_READY | 至少一个有效 IPv6 地址，可能只有链路本地地址 |
| IPV6_GLOBAL_READY | 存在有效的非链路本地 IPv6 地址，含 ULA |
| IPV6_DEFAULT_ROUTE | 收到的 IPv6 默认路由仍有效 |

原有 DEFAULT_ROUTE 和 gateway 继续报告 IPv4 网关，保留 ABI 及既有调用语义。
地址或上述标志变化会推进接口 generation 并通知 Watch。这些状态不证明互联网可达。
IPv4 DHCP 无租约不阻止 IPv6；ApplyInterfaceConfig 继续只管理 IPv4，不重置 IPv6。

数字 scope_id 对应逻辑接口：当前仅 1 有效，链路本地地址省略作用域时选择默认接口。
`fe80::1%1` 可以用于 ParseAddress、ResolveStart 和 TLS host；其他非零编号返回 ENODEV。
给全局地址附加作用域返回 EINVAL。值类型解析仍可表示其他编号，实际使用时才检查网卡。
TLS 证书身份与 SNI、HTTP Host 不携带本地作用域。

IPv6 的 ICMPv6/NDP/MLD 由 lwIP 处理，E1000 接收所需多播帧；未向应用开放组播订阅。
IPv6 发送分片及重组均关闭。UDP 上限按该族 MTU 减去 IP/UDP 头计算：以太网
MTU=1500 时 IPv4 是 1472 字节、IPv6 是 1452 字节；IPv6 也遵守 RA 学到的 MTU。
超限原子返回 EMSGSIZE。TCP 按栈的 MSS/路径 MTU 处理流数据。

## ABI 和对象归属

描述符及输出结构都要填写 `size = sizeof(value)`、`version = XNET_ABI_VERSION`，
其余字段先清零。V1 要求已知版本和准确的结构大小；未知版本/大小/标志报错。
地址、端点及接口地址条目是固定布局的嵌入值类型。

IPv4 使用 `address.bytes[0..3]`，其余字节及 `scope_id` 为零；IPv6 使用全部
16 字节，非零作用域编号在格式化时表现为 `%数字`。IP 字节按网络顺序存储，
端口是主机顺序整数。`ParseAddress` 不进行 DNS 查询，不接受 URL、端口或方括号。
失败不会修改输出地址；格式化缓冲区不足返回 `-ENOBUFS`，不输出截断字符串。

句柄零无效。句柄带不可复用的启动期 ID，并检查进程及映像身份。同进程线程共享
句柄，原生句柄不由 fork 继承，exec/exit 会撤销；POSIX FD 的原有继承语义不变。
NetClose 可关闭 socket、解析任务、取消对象和网络状态订阅。关闭取消对象等价于
先发出取消信号。跨进程/映像使用或再次使用已关闭的句柄返回 `-EBADF`。

应用退出与 exec 先逻辑撤销对象，实际销毁由内核工作线程在最后一个操作引用释放后
完成。正在收发、等待或执行输出复制时，关闭对象不会回收仍被引用的内存。强制终止
线程后，堆操作票据由证明线程栈静止后的清理钩子回收。输入及异步主机名在系统调用
边界复制，后台任务不访问应用指针。

## 收发、期限和取消

结果是零或负 errno；收发返回字节数，WaitMany 返回就绪项目数。函数不设置 POSIX
`errno`。`XNET_CANCELLED` 是 `-ECANCELED`（-125），也可用于旧 SDK 尚无该 errno
名称的情形。

`XNetIoOptions.timeout_ms`：0 立即尝试，-1 无限等待，正数是包含排队的本次调用
总期限，使用单调时钟。`io = NULL` 是立即尝试、无取消对象。普通 I/O 的立即尝试仍需经过内核
工作线程，不提供硬实时的调用延迟保证。零项目、零超时的 WaitMany 只检查取消对象，
在内核直接完成验证和查询，不分配任务或等待工作线程。Open 不等待 DHCP；网络模块尚未初始化时
返回 `-EAGAIN`，未注册原生 provider 时返回 `-ENODEV`。

TCP 收发允许部分完成。一次接收可读取多个已排队的缓冲块，读取上限为调用方提供的容量。
正数表示本地实际处理字节数，发送成功不证明对端已经接收。
容量大于零时接收零表示正常 EOF；零容量 TCP 操作无动作。每个 socket 允许一个
读操作与一个写操作并行，同方向重叠请求返回 `-EBUSY`。暂不可完成时立即调用返回
`-EAGAIN`，有限等待耗尽返回 `-ETIMEDOUT`，信号中断返回 `-EINTR`。

SendAll 仅接受 TCP，成功表示全部提交。失败仍通过 `sent` 返回已提交长度；循环
使用总期限，不会为每一块重新计时。普通 Send 单次最多 65536 字节。

UDP SendTo 一次发送完整报文，零长度报文有效。当前后端不提供 IP 分片，超过接口
MTU 减去 IPv4/UDP 头长度返回 `-EMSGSIZE`。广播需要显式启用广播选项。
ReceiveFrom 返回复制长度，`original_bytes` 是原始报文长度；缓冲区不足设置
`XNET_DATAGRAM_TRUNCATED` 并丢弃余下部分。零容量接收会消费报文并报告其原始长度；
接收零既可能是空报文，也可能是零容量接收，请结合元数据判断。

NetClose 撤销本地句柄；当前后端会中止 TCP 并丢弃尚未发送的数据。需要完整协议交换
时，先 SendAll、Shutdown(SEND)，继续接收对端响应/EOF，最后 Close。
Shutdown 使用 XNET_SHUT_RECEIVE / XNET_SHUT_SEND / XNET_SHUT_BOTH。

取消对象通过 NetCreateCancel 创建，NetSignalCancel 后保持有信号状态，不可重置。
I/O 的 `cancel` 字段引用它；取消不回滚已经提交的数据。关闭 socket 中断尚未完成
的操作，返回 XNET_CANCELLED。已完成的操作仍可交付其完成结果。

## 异步连接和等待

Connect 使用立即选项时，已启动但未完成返回 `-EINPROGRESS`；等待
`XNET_CONNECTION_READY | XNET_ERROR` 后用 NetQuery 检查 `connection_result`。
该结果不会被查询清除；不能仅凭可写判断连接成功。有限时间 Connect 超时或被取消
会终止该次尝试，并将对象保留为 FAILED；重新连接应创建新对象。

WaitMany 使用 XNetWaitItem 数组，每项带 size/version、object、关注 events、返回
ready 和用户 tag。最多 64 项。电平触发；就绪提示在并发消费后可能失效，后续 I/O
仍可返回 EAGAIN。ERROR/CLOSED/INVALID 无需订阅也会返回。

等待超时返回 0，取消返回 XNET_CANCELLED。Wait 超时只结束本次等待，不会取消 DNS
或异步连接。等待开始时无效的句柄返回该项 INVALID，已被等待引用的对象关闭后返回
CLOSED。可以等待取消对象的 DONE。请求入队和完成会唤醒相应线程。网络模块处理完一批
入站包后通知工作线程重新检查就绪状态，工作线程也保留定时检查以处理协议计时器和其他状态变化。

## DNS

ResolveStart 的 XNetResolveDesc 包含 hostname、family（0 自动/IPv4/IPv6）、port、
interface_id、任务 total_timeout_ms 和 cancel。总超时必须是正数，最多 INT32_MAX。
主机名最长 253 字节；Start 返回一个独立的解析任务句柄。

等待 DONE 后调用 ResolveGetResult。任务未完成返回 EINPROGRESS；失败返回任务
错误，例如没有结果的 ENOENT、超时 ETIMEDOUT、取消 XNET_CANCELLED。
结果在任务关闭前稳定，可重复读取。NULL 数组与 capacity=0 仅查询 required；容量
不足返回 ENOBUFS 并写出 required。调用方提供结果缓冲区，无须跨 ABI 释放分配块。

family=IPv4 查询 A，family=IPv6 查询 AAAA；family=0 在 IPv4 已就绪时优先 IPv4，
否则优先 IPv6，并在没有对应类型记录时尝试另一类型。原生解析仍只返回一个候选。
TLS/HTTP 对主机名的首个 TCP 候选失败时，会显式解析并尝试另一地址族一次；首个
连接最多使用 3 秒或剩余总期限的一半，所有尝试共用原有总期限和取消对象。
这是顺序回退，不是完整候选列表或并行连接竞速；数值地址不执行地址族回退。

数值 IP 直接形成结果，不产生 DNS 流量。任务关闭、取消或超时会释放其所有者引用；
尚未回调的 lwIP 查询保留独立回调引用，迟到回调不会访问已释放的调用栈或任务对象。
现有 POSIX 解析路径也复用这一生命周期修正。

## 网络管理与权限

EnumInterfaces/GetInterfaceAddresses 使用相同的 capacity/required 规则。
ID 0 表示默认接口，当前有效 ID 是 1；其他 ID 返回 ENODEV。
InterfaceInfo 分别报告 LINK_UP、STACK_READY、ADDRESS_READY、DEFAULT_ROUTE 和
DNS_CONFIGURED。connectivity 保持 UNKNOWN；这些标志不证明互联网可达。

ApplyInterfaceConfig 支持 DHCP 与静态 IPv4（地址、前缀和网关）；静态无网关时用
family=IPv4、全零字节的网关地址。ApplyDnsConfig 支持一到两个手动 IPv4/IPv6
单播 DNS 服务器，或在 DHCP 策略下选择 AUTO。AUTO 重启 DHCP 并发送 IPv6 路由
请求，允许从 DHCPv4 或 RA RDNSS 学习服务器；纯 IPv6 网络不要求取得 IPv4 租约。
原有默认手动 DNS 223.5.5.5 保留；纯 IPv6 安装应选择 AUTO 或手动 IPv6 DNS。
当前 vendored lwIP 的 RDNSS 能新增服务器并处理显式零 lifetime 的移除，但尚未
完整计时正 lifetime 到期；需要严格过期管理的部署应使用手动 DNS。
Apply 成功表示配置操作已接受，不代表已经取得租约或恢复全部连接；失败后应重新
读取实际状态。Apply 只改变运行状态；持久配置通过独立的保存/重载接口管理。

普通应用可联网和读取状态，无须为 DNS 访问文件节点申请 NV。所有配置写入要求 CS；
权限在提交应用身份上检查，工作线程的内核身份不会授权调用方。原有 socket_set_dns_server
和 socket_set_ipv4_config 边界也检查 CS，因此兼容文件节点不能绕过此要求。

WatchCreate 创建变化订阅；WaitMany 等待 CHANGED，WatchRead 取得代次。事件合并为
最新代次，跨过多个变化时设置 CHANGE_RESYNC，应用应重新读取完整状态。

## 启动配置持久化

`XNET_CAP_SAVED_CONFIG` 表示内核包含持久配置服务，网络 provider 尚未注册时也可
读取或保存策略。实际保存目前支持 FAT 与 ext4；易失性或不支持的文件系统返回
EOPNOTSUPP，不宣称配置已经持久保存。存储位于当前根下的
`/config/network/settings.0.conf` 和 `settings.1.conf`，不与 `/etc/resolv.conf`、
`/system/config` 或旧 `/run/NetworkManager` 文件自动同步。

| 接口 | 行为 |
| --- | --- |
| NetGetSavedConfig | 读取最新有效快照；无配置时返回禁用的 DHCP/自动 DNS 模板、revision=0 |
| NetSaveConfig | CS 必需；复制并校验整个策略，保存到另一槽，不立即应用 |
| NetReloadConfig | CS 必需；重新读取并校验，再应用已启用策略 |
| NetGetConfigStatus | 查询启动/最近一次重载的修订、读取结果、应用结果与状态标志 |

`XNetSavedConfig` 包含 size/version、flags、revision、嵌入的 `XNetInterfaceConfig`
与 `XNetDnsConfig`。V1 支持默认逻辑接口 ID 0/1，保存后规范为 1。嵌入描述符也要
填写准确的 size/version、清零保留字段。`XNET_SAVED_ENABLED` 启用启动恢复；
`XNET_SAVED_RECOVERED` 表示发现损坏槽并选择了另一个有效快照，未必是较旧的快照；
Save 接受并忽略此诊断位。

DHCP 策略要求地址、网关、前缀全部清零；不能把本次租约地址写成固定配置。
静态策略要求有效单播 IPv4、1..32 的前缀以及全零或同一子网的有效网关；拒绝
环回接口地址、网络/广播主机地址和自身网关。/31 按双端点地址处理；/32 可无网关。
手动 DNS 支持一到两个有效 IPv4/IPv6 单播地址，未使用的地址项清零；链路本地
IPv6 DNS 可指定作用域 1。自动 DNS 只与 DHCP 策略组合，server_count 及地址项为零。全体字段在任何运行状态变动前完整验证。

普通 Save 要求 revision 与当前有效快照一致，冲突返回 ESTALE；应用应重新读取后
重新决定修改。不要自动重试覆盖。`XNET_CONFIG_ANY_REVISION` 是 CS 调用者显式替换
状态的选择，允许修复两槽均损坏的记录。修订耗尽返回 EOVERFLOW，不绕回零。

禁用通过保存 flags 清除 ENABLED 的有效策略实现。先提交另一槽的禁用记录，再将
相同修订镜像到原槽；只有两份均同步并回读成功才返回成功。这样单槽损坏不会重新
选中旧启用策略。重启或重载时不覆盖后端默认/当前配置。禁用不等于
立即启用 DHCP；需要改变当前连接时仍应显式 Apply。

每次只覆盖另一槽，先使提交标记失效，再写包含 CRC32 的完整文本，最后提交标记并
执行文件系统同步、关闭与回读校验。记录最长 1023 字节，采用固定字段顺序和格式；
单个 IPv4 DNS 继续写入 xnet-1；IPv6 或双 DNS 写入 xnet-2，新增 server_count/server2，
旧 xnet-1 记录继续可读。新格式中的 DNS 地址使用公开地址编解码器的规范格式。
重复/未知字段、非法地址、校验不符、缺失提交标记或尾部多余数据均无效。较新槽损坏
而旧槽有效时返回旧策略并设置 RECOVERED；两槽都无效返回 EBADMSG。显式 I/O、
内存、命名空间错误不会被当作“文件不存在”。服务拒绝符号链接和非常规节点。

Save 失败或被信号中断后，保存结果可能不确定，例如最终同步失败但新记录已写入。
应重新读取确认。双槽保留旧记录，可处理验证失败与短写；它不替代文件系统的断电
一致性机制，也不提供任意硬件故障下的原子性承诺。

原生 worker 在网络栈具备 STACK_READY 后、处理首次运行配置请求之前执行一次启动
恢复；不等待 DHCP 租约。配置缺失/禁用时保留 provider 默认行为。读取失败不会
应用任何字段；后端应用失败可能已经改变部分运行状态，必须查询实际地址/DNS。
当前组合应用不提供回滚事务，也不保证保留已有连接。

`XNetConfigStatus` 的 DONE 表示上次恢复尝试已结束，包括失败；ENABLED/RECOVERED
说明读取的快照，APPLIED 表示该次启用策略应用成功。load_result 非零时
apply_result=XNET_CANCELLED 表示未尝试应用。状态记录不是当前网络状态的替代：
后续 runtime Apply 和保存不会改写这份恢复历史。

此目录由原生服务维护。普通应用即使拥有 NV/CS，也不能通过文件写入、删除、移动
或硬链接修改/导出记录及其祖先目录；只读访问按普通文件策略检查。CS 在提交应用
身份上检查，VFS 工作只由永久内核 worker 在无 registry 自旋锁时执行。保存输入
在系统调用边界复制，进程退出不能把应用指针留给存储任务。

`netcfg` 提供 `save / reload / forget`，并显示保存修订与最近恢复结果。保存操作
仅请求 CS；原来的运行时命令保持其行为。基础镜像和安装器临时根都创建空的
`/config/network`，不分发本机快照，不会在重建镜像时迁移已有安装。

## TLS/HTTP 的执行与生命周期

TLS 和 HTTP 句柄是 SDK 用户态对象，不可传给 NetWaitMany/NetClose，也不是 POSIX FD。
它们只依赖原生 XNet 传输接口，不向应用暴露 lwIP 或 Mbed TLS 结构。

Start 复制描述符指向的主机名、URL、请求头、请求体及内存 CA。它建立操作并立即返回；
Wait/Send/Receive/Read 在调用线程中推进 DNS、连接、握手和协议处理。没有后台线程
调用应用代码；查询函数只返回已有状态。因此 Start 后必须持续调用这些推进函数。
加密计算和证书解析不能在中途抢占，本次调用的超时不构成硬实时 CPU 执行期限。

同一对象一次只允许一个推进或查询调用，重叠返回 EBUSY；不同对象可由不同线程处理。
Cancel/Close 可由另一线程调用：立即撤销/发出信号，已进入调用保留内部引用，返回后
才销毁上下文。Close 不承诺发送完队列中的数据。不要强行终止正持有用户态加密锁或
分配器锁的线程；该情形不提供锁恢复保证。

SDK 在首次使用时记录进程身份。fork 之前使用过 TLS/HTTP 后，子进程调用该 SDK
返回 ECHILD，直到 exec 建立新运行时；这样不会等待从父进程复制的锁。父进程继续可用。
继承这些 SDK 句柄不会赋予子进程对内核 XNet 对象的访问权。

## 通用 TLS 客户端

| 操作 | 作用 |
| --- | --- |
| TlsConnectStart | 复制 XTlsConnectDesc，返回会话句柄 |
| TlsWait | 推进握手，等待 READY/READABLE/WRITABLE/EOF/ERROR |
| TlsGetPeerInfo | 读取状态、结果、证书失败标志、协议、密码套件、对端地址 |
| TlsSend / TlsReceive | 二进制安全的部分收发 |
| TlsShutdown | 发送 TLS close_notify，继续允许接收 |
| TlsCancel / TlsClose | 取消会话 / 撤销并关闭句柄 |

连接描述符含 host、port、server_name、CA、总连接期限和取消对象。server_name
默认使用 host，同时用于 SNI 和证书身份检查；显式指定它可连接数值地址并校验 DNS
身份。TLS 总连接期限为正毫秒数，0 选择 30000；覆盖 CA 准备、DNS、TCP 和握手，
握手成功后不再限制会话寿命。Send/Receive/Shutdown 的单次期限沿用 XNetIoOptions。

CA 可以是最多 4 MiB 的 PEM/DER 内存块，或一个文件路径，两者互斥。都未提供时，
按顺序寻找 `/etc/ssl/certs/ca-certificates.crt`、`/etc/ssl/cert.pem`、
`/system/ssl/certs/ca-certificates.crt`、`/system/ssl/cert.pem`。只有路径不存在才尝试
下一项，权限错误、空文件、解析错误均向调用者报告，不降级验证。读文件只使用已有
权限，不弹出文件授权窗口；应用需要授权时先显式调用文件权限 API，或者传入内存 CA。

最低 TLS 版本为 1.2。证书链、主机名/IP SAN 和有效期必须全部通过，没有跳过验证
选项。失败分类区分 TRUST、VERIFY、ENTROPY、CLOCK、PROTOCOL 和 TRANSPORT；
verify_flags 区分过期、尚未生效、身份不符、不受信任和其他证书错误。backend_error
只供诊断，不构成稳定的跨版本错误枚举。

当前复用项目既有 Mbed TLS 对象集，并明确采用其 Apache-2.0 许可选项；没有导入
新的加密依赖或修改第三方源码。启用 ALT 互斥锁，先单次初始化 PSA，支持并发会话。
生产配置关闭库内自测，避免把自测的 rand/宿主运行时依赖带入普通原生客户端。

随机源通过内核 getrandom 接口统一取得，按 RDSEED → virtio-rng → RDRAND 选择可靠种子，
再由安全播种的 ChaCha20 生成器输出；用户态不直接执行随机指令。未就绪时明确失败并清零
整个输出，不把时钟或地址当作密码学熵。详见 [随机源说明](RANDOMNESS.md)。
库配置仍关闭其旧宿主 time/gmtime 适配；证书回调使用真实 CLOCK_REALTIME，保留
库的其他验证标志。时钟早于 2020-01-01 视为尚未设置，TLS 返回 CLOCK/ERANGE。
旧 HTTPS 客户端也接入了相同随机源、互斥锁和有效期检查。

TlsWait 返回 1 表示有事件，0 表示本次尚未就绪或等待耗尽，负值表示调用错误或取消。
ERROR 即使未订阅也会报告；随后读取 PeerInfo 取得稳定的会话错误。READABLE 是
继续尝试解密的提示，底层 TCP 可读不一定意味着完整 TLS 记录已经到达。

单次 Send/Receive 参数最多 65536 字节；Send 实际提交前缀最多 16384 字节。
非阻塞 Send 返回 EAGAIN 时 SDK 已保存这一前缀，重试必须提供相同内容，可更换
调用缓冲区；不同内容或更短前缀返回 EBUSY。有限写超时会终止会话，避免无法判断
已提交的 TLS 记录。普通读超时保留会话，可继续读取。

TlsReceive 在收到 close_notify 后返回零。只有 TCP EOF、没有 TLS 关闭通知时返回
EPROTO，防止把截断当成完整消息。TlsShutdown 应在完成发送后显式调用；Close
自身立即中止传输。取消不会回滚已经发送的应用数据。

## 流式 HTTP/HTTPS 客户端

HttpRequestStart 接受 XHttpRequestDesc：URL、方法（NULL 为 GET）、额外请求头、
固定二进制请求体、总期限、响应上限、重定向上限、取消对象和 HTTPS CA。方法是
最长 32 字节 ASCII token；CONNECT 返回 EOPNOTSUPP。请求体最多 1 MiB，Start 时复制。
当前不提供上传流、
代理隧道、协议升级、自动解压、Cookie 存储或身份验证协商。

URL 最多 4095 字节，接受 http/https、显式端口及 IPv6 方括号地址，例如
`https://[2001:db8::1]/`。本地扩展允许 `[fe80::1%1]`，直接使用数字作用域，
不执行旧 `%25` 作用域转义解码；它不是通用 URI 交换格式。作用域仅供本机选网卡，
不进入 HTTP Host 或 TLS 身份；参见 [RFC 9844 的本地作用域规则](https://www.rfc-editor.org/rfc/rfc9844.html#section-6)。
不接受用户信息、空白、反斜杠或非 ASCII URL；
调用方应先编码路径与国际化域名。片段不发送到服务端。

SDK 生成 Host、Connection 和 Content-Length，默认使用 Connection: close，不允许额外请求头覆盖
Host、Connection、Content-Length、Transfer-Encoding、Expect、Upgrade、Trailer。
请求头名字必须是 token，值不允许 CR/LF 注入。响应按 CRLF 严格解析，不接受折行。
额外请求头和每组响应头各最多 64 项、共 32768 字节，响应单行最多 8192 字节；
中间响应总量同样有界。

HttpWait 推进请求并报告 HEADERS_READY、BODY_READY、DONE、ERROR。HttpRead
从固定 8 KiB 输入缓冲区向调用者复制响应体，不分配完整响应。HEADERS_READY
保持就绪，调用方处理头后应改为等待 BODY_READY/DONE。若只等待 DONE，而缓冲
中已有尚未消费的响应体，Wait 返回 0；必须调用 Read 消费数据后才能继续完成。

HttpGetResponseInfo 返回状态、HTTP 状态码、最终 URL、重定向次数、已交付 body_bytes，
及长度/分块标志。只有 LENGTH_KNOWN 时 content_length 才代表声明的长度。
HttpGetHeader 按大小写无关的名字和重复项索引复制字段值，required 包含终止 NUL；
原始重复头不会被自动拼接。HttpGetTlsInfo 返回当前或已经关闭的最后一跳 TLS 诊断，
尚未创建 TLS 会话时返回 EINPROGRESS，普通 HTTP 返回 EOPNOTSUPP。
HTTP 4xx/5xx 是正常状态码，传输/协议错误才使用负 errno。

支持 Content-Length、唯一且为 chunked 的 Transfer-Encoding、关闭定界，以及
HEAD、204、205、304 无响应体。相互冲突的长度、TE+CL、非法分块或提前 EOF
返回 EPROTO。chunked 的结束块和 trailer 必须完整；trailer 验证后丢弃，不作为
普通响应头公开。HTTPS 关闭定界必须收到 TLS close_notify。

max_response_bytes=0 表示不设置总响应体限制，仍使用固定缓冲；设置上限后，
声明长度或下一块超过剩余额度时返回 EMSGSIZE。关闭定界响应可能先交付允许的
前缀，再在下一次读取报告超限。Read 可能先返回已复制字节，后续调用再报告错误。

总期限使用单调时钟，0 默认 30000 ms，-1 取消总请求期限；TLS 建连仍有独立的
默认 30000 ms 握手上限。期限包括应用未消费响应体的时间，不会因分块或重定向
重新计时。单次 Read 超时一般保留请求；总期限耗尽或取消使整个请求失败。

重定向默认关闭。max_redirects 可显式设置 1..10；达到上限返回 ELOOP。支持
301/302/303/307/308、相对路径与点段处理；301/302 的 POST 和 303 的非 HEAD
改为 GET，307/308 保留复制的二进制请求体。跨源时去掉 Authorization、
Proxy-Authorization 和 Cookie；HTTPS 到 HTTP 返回 EACCES。应用若允许其他
目标限制，应在 URL 输入边界执行自己的策略。

GET/HEAD 可通过 `request.flags = XHTTP_REUSE_CONNECTION` 显式启用进程内连接复用；
其他方法仍关闭连接。`flags` 与旧的零值 `reserved` 字段共用原来的 ABI 位置，未知位返回
EINVAL。池最多保留 4 条空闲连接，空闲期限 15 秒；没有 HTTP pipelining。
只有响应长度或完整 chunk/trailer 已消费、未关闭且没有多余输入的连接才进入池。
取消、协议错误、截断、关闭定界和重定向跳转均关闭本次连接。

复用按协议、主机、端口、TLS 身份和信任配置隔离。默认 CA 文件每次取用连接前按当前
权限和查找顺序重新读取，内容或权限变化会放弃该连接；证书验证规则保持一致。
关闭旧请求的句柄或取消对象不会取消已借给另一个请求的连接。
`xapi_HttpCloseIdleConnections()` 可清空空闲池，例如用户要求刷新时调用；活动请求继续
由自身句柄管理。没有设置复用标志的应用保持原来的逐请求关闭行为。

```c
XHttpRequestDesc request = {0};
request.size = sizeof(request);
request.version = XHTTP_ABI_VERSION;
request.url = "https://example.com/data";
request.max_response_bytes = 4 * 1024 * 1024;
XHttpHandle handle = 0;
XNetIoOptions io = {sizeof(io), XNET_ABI_VERSION, 5000, 0, 0};
int64_t result = xapi_HttpRequestStart(&request, &handle);
if (result == 0) {
    unsigned char block[4096];
    while ((result = xapi_HttpRead(handle, block, sizeof(block), &io)) > 0) {
        /* 消费 block[0..result)，不能用 strlen 计算二进制长度。 */
    }
    /* result == 0: 消息完成；负数: 检查超时/错误并决定是否继续。 */
    xapi_HttpClose(handle);
}
```

## 构建与链接

Ninja 把 TLS/HTTP 和既有 Mbed TLS、编译器 builtins 合并为 `out/xapi/libxnet.a`，
普通应用的链接组自动包含它；只有引用的成员被提取。使用 Native TLS 不会带入
浏览器的宿主 libc 兼容实现。自定义链接器命令应将该库和应用对象放在同一个
`--start-group/--end-group` 中，同时保留原有 XAPI、启动和分配器对象。

浏览器的资源加载使用主线程协作队列，最多同时推进 4 个请求；图片下载和解码在首屏
之后逐步完成，DOM 的布局、绘制和资源查询回调不发起同步网络等待。普通导航只跨页
复用明确声明且仍有效的 max-age 资源，尊重 Age、no-cache、no-store 和 Vary: *；手动
刷新重新请求资源并清空空闲连接。可重试的传输故障最多尝试 3 次，间隔 2 秒和 5 秒，
界面显示原因及倒计时，停止或新导航会取消旧页面的资源任务。

浏览器使用 56px 的原生导航栏；窄窗口将地址栏与操作按钮分行。刷新和停止共用一个
按钮，Ctrl+L 聚焦地址栏，Ctrl+F 打开页内查找，F3/Shift+F3 遍历匹配项，F5 重新加载，
Esc 关闭浮层或停止加载。开始页无需联网。菜单可切换当前窗口的明暗外观，网页继续
使用自己的 CSS 和配色；切换浏览器外观不重新布局或清屏网页。

暂时性网络故障在提示条中展示原因、下一次尝试及倒计时；失败耗尽后使用独立错误页，
错误码和底层诊断按需展开。部分资源失败时保留正文，并提供详情入口。地址栏的连接
信息只在主文档成功通过 HTTPS 验证后显示加密状态，不把图片请求的成败当作页面安全
结论，也不提供跳过证书验证的操作。

生成构建图时浏览器默认使用独立的分箱堆对象 `out/browser/stdlib_bins.o`，其余应用仍使用
原来的 XAPI 分配器。比较或回退时可运行
`BROWSER_HEAP_BINS=0 python3 tools/gen_ninja.py --out build.ninja` 后重新构建；恢复默认时
去掉该环境变量并再次生成。性能修复应与新内核一起安装：异常和调度入口的 FPU 状态
保护关系到优化后的分配器及 TLS 正确性，参见 [FPU 回归说明](FPU_CONTEXT.md)。

### 浏览器下载文件

点击附件、压缩包、PDF 等文件链接时，浏览器会显示文件名和“保存”按钮。也可以右键点击
链接或图片，或者在地址栏输入文件网址后按 Ctrl+S。菜单中的“下载当前网址”与 Ctrl+S
相同，会重新请求该网址。浏览器支持同源链接和 `data:` 链接的 HTML `download` 属性。
普通图片、样式表和脚本作为网页资源加载时不会触发保存提示。

点击“保存”后，文件写入 `/users/<用户名>/Downloads/`。浏览器优先采用服务器提供的
UTF-8 `filename*` 或 `filename`，其次采用链接建议的名称和最终网址的文件名。同名文件
自动编号，例如 `报告 (1).pdf`。提示条显示已下载字节数，已知总大小时还会显示百分比。
按 Esc 或点击停止按钮可取消，浏览器会删除未完成的文件并返回原页面。切换网址也会中止
当前传输。确认提示保留 90 秒。

HTTP 和 HTTPS 下载沿用浏览器的 Cookie、重定向和证书验证流程。浏览器请求
`Accept-Encoding: identity`，直接分块写盘，单次传输最多 30 分钟，文件大小上限为
4 GiB 减 1 字节。若服务器仍使用 HTTP gzip 内容编码，压缩数据和解压后的数据均受
8 MiB 的网页缓冲区限制。普通 `.gz` 文件在未设置该内容编码时按原始字节保存。

## 最小 TCP 调用顺序

```c
XNetOpenDesc desc = {sizeof(desc), XNET_ABI_VERSION, XNET_IPV4, XNET_TCP, 0, 0, {0, 0}};
XNetIoOptions io = {sizeof(io), XNET_ABI_VERSION, 5000, 0, 0};
XNetEndpoint peer = {0};
XNetHandle socket = 0;
xapi_NetParseAddress("192.0.2.10", &peer.address);
peer.port = 9000;
/* 每一步均应检查返回值；Send/Receive 需要处理部分完成。 */
xapi_NetOpen(&desc, &socket);
xapi_NetConnect(socket, &peer, &io);
/* SendAll / Receive / Shutdown / Close */
```

## 验证

```sh
python3 -m unittest discover -s tests -p test_xnet.py
python3 -m unittest discover -s tests -p test_xnet_settings.py
python3 -m unittest discover -s tests -p test_xhttp.py
python3 -m unittest discover -s tests -p test_xtls.py
python3 -m unittest discover -s tests -p test_fd_lifetime.py
python3 tools/gen_ninja.py --out build.ninja
ninja -f build.ninja all
python3 tests/run_xnet_qemu.py
python3 tests/run_xnet_config_qemu.py
python3 tests/run_xhttp_qemu.py
python3 tests/run_xnet_ipv6_qemu.py
python3 -m unittest discover -s tests -p 'test_browser*.py'
python3 tests/run_browser_qemu.py
python3 tests/run_browser_https_qemu.py
python3 tests/run_fpu_context_qemu.py
```

主机测试执行真实内核服务和 SDK，覆盖地址值、连接成功/失败/超时、部分收发、
取消、UDP 空包和截断、句柄隔离、输出复制时关闭、退出回收、CS 检查和订阅。
另用真实 provider DNS 函数验证取消后的迟到回调、缓存命中、无结果与分配错误。

HTTP 主机测试执行真实 SDK 状态机，以可控制碎片的传输替身验证分帧、重定向、
超限、超时和关闭/取消时的引用生命周期。TLS 主机测试重新编译同一组 vendored
Mbed TLS 源码与同一配置，启用 ASan/UBSan，使用真实 loopback socket 和 TLS
服务器；传输适配器只允许连接回环地址。通过测试替换时钟/随机源函数符号注入故障，
正常路径使用真实硬件随机源。Python TLS 证书夹具使用主机已安装的 cryptography，
不把它链接进系统或应用。

QEMU 脚本克隆当前普通 FAT XJ380.img，将新内核、模块和用户态探针放进副本，
只连接本机 TCP/UDP 或 HTTP/TLS 服务器。HTTP 测试仅在副本中安装临时 CA 和代表性
测试应用。脚本不修改原镜像、不访问互联网，不宣称完整 GUI 交互或干净关机回归。
需要运行工具能够创建本机 socket。IPv6 脚本另需 unshare/ip/mount，使用独立用户和网络
及私有挂载命名空间运行 DNS 的固定 53 端口，并仅在该空间中挂载临时 resolv.conf，
使 libslirp 能向 guest 通告本地 IPv6 DNS；无需 sudo，不修改宿主文件或网络设置。

## 本次验证记录

- 全量 `ninja -f build.ninja all -j4` 通过。
- XNet 的 4 项主机测试通过，包含真实服务/SDK、迟到 DNS 回调、C ABI/镜像一致性
  和系统调用编号检查；服务与回调测试启用 ASan/UBSan。
- FD 生命周期、进程退出、普通启动和权限相关的另外 8 项主机测试通过。
- HTTP 的 2 项主机测试通过，覆盖协议/生命周期和 C ABI/头文件镜像一致性；真实
  Mbed TLS 的 1 项集成测试通过，包含 TLS 1.2/1.3、证书拒绝、随机源/时钟故障、
  截断、EAGAIN 重试、等待中关闭、并发会话和 HTTPS 流式收发。
- 四 CPU TCG QEMU 的真实用户态探针通过 35 项检查，包括二进制 TCP 回显、半关闭、
  UDP 空包/截断、取消、静态地址、DHCP、手动/自动 DNS、订阅、CS 拒绝和重复回收。
  用户进程退出后继续观察两秒，没有发现页错误。
- QEMU 结果保存在 `/tmp/xj380-xnet-qemu-tiggvg2y/result.json`，同目录保留串口日志、
  启动参数和独立测试磁盘。该测试通过主机 monitor 停止，不代表干净关机验证。
- 第二阶段四 CPU TCG QEMU 通过 95 项检查，包括 TLS 1.2/1.3、主机名/IP SAN、
  过期/尚未生效/不受信任证书拒绝、HTTP/HTTPS 二进制流、分块、相对重定向、
  截断、取消、重复回收，以及旧 HTTPS 客户端的正常请求和过期证书拒绝。
  sigtest、libctest、posixdemo 正常退出；shell 和计算器创建窗口并由内核回收。
  进程退出后继续观察两秒，没有发现页错误；结果保存在
  `/tmp/xj380-xhttp-qemu-s01swld_/result.json`，该次测试同样由主机 monitor 停止。
- 第三阶段的 21 项主机测试通过：XNet 4、持久存储 1、权限 3、特殊权限 2、镜像布局 3、
  FD/退出各 1、启动 3、HTTP 2、真实 TLS 1。持久存储测试使用独立 Python/zlib
  编码向量，逐字节截断/翻转并注入每个写入阶段的短写、同步、空间、读取和关闭错误；
  FAT 写入分支与 ext4 同步分支均有适配器覆盖。
- 第三阶段使用同一个 FAT 磁盘副本进行了 6 次四 CPU TCG 冷启动，通过 99 项检查：
  存储与运行状态分离、静态/DHCP/DNS 恢复、过期修订拒绝、CS 边界、文件绕过拒绝、
  新槽损坏回退、禁用后新槽再次损坏、两槽均损坏的诊断和显式恢复。每次实际连接
  本机 TCP 回显服务器；各次退出后观察两秒。结果为
  `/tmp/xj380-xnet-config-qemu-82crr536/result.json`。
- 第三阶段重跑 HTTPS/应用 QEMU 回归，通过 97 项检查，增加了新 netcfg 窗口创建及
  内核回收；结果为 `/tmp/xj380-xhttp-qemu-cy11_fs6/result.json`。这些测试使用主机
  monitor 停止，不是干净关机或断电测试；持久化 QEMU 证据覆盖 FAT，ext4 同步路径
  的新增逻辑由主机故障适配器验证。

- IPv6 阶段全量 `ninja -f build.ninja all -j4` 通过，21 项网络及关联主机测试通过。
  DNS 回调测试使用真实 lwIP 地址/作用域类型，新增纯 IPv6 优先、数字作用域、
  不支持的 mapped 地址及迟到回调；接口缓存覆盖 5 个地址和短缓冲区/订阅。
  持久存储包含独立 Python/zlib 的 xnet-2 IPv6 向量；TLS 主机测试在 IPv4、IPv6
  回环上分别执行同一套 TLS 1.2/1.3、安全失败及 HTTP 测试，并检查另一地址族回退。
- IPv6 阶段四 CPU TCG QEMU 的双栈、纯 IPv6、纯 IPv6 配置恢复三次冷启动分别
  通过 49/51/53 项检查，共 153 项：SLAAC/RA、链路本地作用域、独立 `::1` 回环、
  TCP 监听/接受/二进制流、UDP 空包/截断/MTU/族隔离、IPv6 DNS/AAAA、RDNSS、
  IPv6 IP SAN 和域名证书校验、HTTP chunked/重定向、连接回退、双 DNS 保存与恢复。
  本地服务观察到 12 次 TCP/UDP 回显、15 次 HTTP 请求；结果与网络抓包保存在
  `/tmp/xj380-ipv6-qemu-naa8z7g8/result.json` 所在目录。测试网络/挂载均与宿主隔离。
- IPv6 阶段原有 IPv4 XNet 的 35 项和 TLS/HTTP/应用的 97 项 QEMU 回归通过，
  结果分别为 `/tmp/xj380-xnet-qemu-lhgs2jlf/result.json`、
  `/tmp/xj380-xhttp-qemu-4_pj4j3h/result.json`。持久策略的六次冷启动、99 项检查
  同样通过，结果为 `/tmp/xj380-xnet-config-qemu-tcy0svru/result.json`。
  上述 QEMU 测试仍通过主机 monitor 停止，不表示干净关机或断电验证。
- 扩展运行 28 项 `test_gen_ninja` 检查时有 27 项通过，一项既有图形初始化测试
  `test_product_input_is_initialized_synchronously_before_graphics_worker` 失败。
  它从 `dlmain` 后查找 `fbc_addr = fbc`，但当前 HEAD 已将初始化放在此前的
  `graphics_start`；本次未修改图形代码或该测试。网络相关的 21 项测试全部通过。

## 浏览器原生 GET 表单与 Cookie

浏览器在 litehtml 布局树中绘制原生网页控件。文本输入支持 UTF-8 中文提交、按字符退格、
方向键、Home/End、Shift 选择、剪贴板粘贴和 Tab 焦点切换；页面输入框向系统注册独立的
IME/剪贴板上下文。支持文本、密码、隐藏字段、提交/重置按钮、复选框、单选框、文本区和
基础选择框。选择框当前通过激活循环切换选项，尚无下拉弹窗；文件上传不在本阶段范围内。

GET 表单按所属 form 收集成功控件，保留隐藏字段，排除禁用、未勾选及非本次提交的按钮，
使用 UTF-8 application/x-www-form-urlencoded 编码，支持相对 action、base URL 和提交按钮
覆盖。GET 替换 action 的查询串并保留片段。POST 等尚未实现的方法显示提示，不会改成 GET。
历史返回恢复用户编辑值和滚动位置；密码和服务器新返回的隐藏会话字段不从历史记录恢复。
资源重建通过稳定控件键恢复编辑状态，旧 DOM 的剪贴板请求不能写入新控件。

Cookie 保存在当前浏览器进程内存中，退出后清空。支持重复 Set-Cookie、重定向每一跳的
收取和发送、Path、Secure、Max-Age/Expires、SameSite 和安全名称前缀。尚未引入公共后缀表，
因此匹配父域的 Domain 属性保守地限制到实际设置 Cookie 的主机，不共享给兄弟子域。
Cookie 更新或过期改变缓存代次；依赖 Cookie 的响应不跨导航复用。HTTPS 证书验证和禁止
HTTPS 降级重定向保持生效。HTML 渲染上限为解码后的 2 MiB；总响应、资源队列及图片预算
继续受限。

验证命令：

```sh
XJ380_BROWSER_HOST_OBJECTS=/tmp/xj380-browser-host python3 -m unittest discover -s tests -p 'test_browser*.py'
python3 tests/run_browser_forms_qemu.py
python3 tests/run_browser_forms_qemu.py --live
# WSL 直连不可用且 Windows 本地 CONNECT 代理可用时：
python3 tests/run_browser_forms_qemu.py --live-relay
```

QEMU 脚本使用磁盘副本及本地搜索服务器验证中文输入、真实系统剪贴板、GET 隐藏参数、
重定向 Cookie、结果链接、翻页、返回和再次搜索，并保存截图与请求日志。`--live` 另行访问
真实百度；其网络错误、验证码、结果页和实际结果/翻页操作单独记录，不能用本地回归通过
代替真实网站成功。该轮基线尚无通用 JavaScript/DOM 执行能力；新增运行时的支持范围见下文。

`--live-relay` 仅在测试探针中转发公开百度域名的 HTTP/TLS 字节，经 Windows 本地
`127.0.0.1:7890` CONNECT 代理出站。真实域名解析、SNI 和证书校验仍由 guest 完成；
不改写响应、不注入 CA，也不改变发布浏览器的网络路径。结果文件单独记录此传输方式。

`--live-http` 显式从 HTTP 首页开始真实站点测试，用于区分 HTTP 入口与 HTTPS 脚本跳转；
它不会改变产品浏览器的 HTTPS 重定向策略。

接入 JavaScript 前的实测（2026-11-01）：构建、浏览器主机回归及剪贴板专项通过；QEMU 本地搜索链
29 项检查通过。经测试专用宿主转发后，真实百度 HTTPS 首页返回 227 字节的脚本降级
导航；显式 HTTP 首页返回约 740 KiB，可以显示页面，但 CSS 隐藏了原生
`#form.virtual-form`，实际搜索交互依赖脚本生成的控件和 DOM 事件。因此该轮尚未达到
真实百度中文搜索、结果访问和翻页的验收目标。详细结果和截图位于构建目录
`out/browser-verification/verification.json`，不能把其中的本地回归 PASS 当成实站通过。

浏览器将解码后的 straight-alpha RGBA 图片先与网页绘制表面执行 source-over 合成，再通过
`xapi_WriteBufferA` 上传。该 API 是 RGBA 复制操作，不会替调用方混色；直接写入图片透明
像素会清除网页背景的 Alpha，导致桌面穿透。透明图片和 CSS rgba 填充共用合成规则，
完全透明像素保留目标、不透明图片保留直接上传路径；半透明目标的 Alpha 也参与计算。
运行 `python3 tests/run_browser_alpha_qemu.py` 可在无网络的 QEMU 副本内验证真实 PNG、
半透明颜色、缩放裁剪和目标 Alpha，并保存像素检查结果与截图。

## 浏览器 JavaScript 与活动 DOM

浏览器已接入 MIT 许可的 QuickJS 核心，来源、版本、归档校验值和本地集成差异见
`third_party/quickjs/XJ380_INTEGRATION.md`。网页脚本在浏览器事件线程上执行；不链接
QuickJS 的 shell、文件系统、进程或原生模块加载接口。每个文档使用独立运行时，设置
64 MiB JS 堆、栈与执行工作量上限；浏览器还限制单段脚本、总脚本字节数、脚本个数和
动态 DOM 节点数量。无限循环会中断并记录错误。

QuickJS 的数学调用使用浏览器私有的 `xj380_js_*` 实现，避免继承现有用户运行时中
不兼容的浮点调用约定和大参数三角函数循环；不改变内核、TLS 或其他应用的数学符号。
其中的 musl 数学源码及许可证、来源校验值见 `third_party/musl_math/README.md` 和 `UPSTREAM.json`。
主机回归包含极大参数、非整数、非有限值和原生函数导出检查，QEMU 探针另外验证实际
用户态 ELF 中的执行结果。

原先的字面量脚本兼容语法已替换为真实 JavaScript 执行。经典内联、外链、defer/async
以及脚本插入的外链可以操作同一棵 litehtml DOM，保留节点和事件监听器身份。支持基础
选择器、属性、文本、HTML 片段、节点创建/插入/移除/克隆、style/classList、表单值、
DOMContentLoaded/load、捕获/冒泡与取消默认动作、定时器、Promise 微任务和基础
MutationObserver。原生中文输入触发 input；点击和提交经过页面事件处理后才执行默认动作。
原生左键输入派发 mousedown、mouseup、click；脚本元素的 load/error 不冒泡到 window。
script/style 源码及 textarea/title 的文本按各自解析上下文保留，避免将模板和 CSS 拆成
大量布局文本节点。DOM 相邻节点通过原生树查询，临时集合的方法共享函数，不形成数组自循环。
浏览器旧式 RegExp 捕获属性和 Storage 原型也提供通用实现，供现有站点模块加载器使用。
表单对象支持按 name/id 访问唯一所属控件，包含通过 form 属性关联的外部控件，并跟随
改名和移动更新；尚未提供同名多控件的完整 RadioNodeList。链接对象提供 href 及基础
URL 分量读写，供站点导航和同源检查使用。
脚本发起的导航和 form.submit 在 VM 返回后处理，避免网络导航或重建文档重入运行时。

DOM 包装对象的父子边和监听器状态接入 QuickJS 的循环垃圾回收，文档只保留当前根；
已移除但仍被脚本引用的子树保留节点身份和监听器，待执行脚本由加载器暂时保留。
DOM 按实际存活数量计入 50,000 个节点上限，初始解析、片段和深克隆都计入预算；反复创建后
丢弃节点不会累加消耗永久配额。定时器批次在回调结束后检查真实经过时间，让资源队列
有机会继续推进；单个脚本仍受执行工作量限制。

`queueMicrotask` 和内部 MutationObserver 交付直接进入 QuickJS 原生任务队列，不依赖
页面可替换的全局 Promise 或其原型方法。各微任务与观察回调独立报告异常，其他待执行
任务继续推进；执行工作量上限仍保留。该边界避免 Promise 兼容层反向调用
`queueMicrotask` 时形成递归并累积错误堆栈。

XMLHttpRequest 通过原有 HTTP/TLS 通路执行同源 GET，保留实际响应状态和失败；初始 URL
及重定向后的最终 URL 都检查同源。POST、额外请求头、跨源读取及未实现的响应类型明确
失败。document.cookie 使用现有 Cookie jar，隐藏 HttpOnly Cookie，并拒绝脚本覆盖它们。
HTTP 响应支持单个完整 gzip member，复用第一方归档解压器并校验头、CRC 和实际展开大小；
编码数据与展开数据都受响应预算限制，损坏、超额或未实现的编码不会按成功响应处理。

这是基础 DOM 集成，并非完整 Web 平台：当前先解析文档再执行初始脚本，document.write
追加到 body；尚无完整 HTML 增量解析、ES 模块加载、Worker、Canvas 或完整浏览器布局 API。
localStorage/sessionStorage 目前只在当前文档的运行时内保存。复杂网站的框架兼容性必须
通过真实页面验证，不能从语法支持或本地示例成功推断实站可用。
MutationObserver 当前通过登记集合保留观察目标；调用 `disconnect()` 会释放登记，尚未
实现对孤立观察子树的弱登记回收。HTML 片段另有保守的标记数量预检。
行内 SVG 通过第一方替换元素接入既有图片解码、缓存与 Alpha 合成路径，保留真实 DOM，
支持 width/height、viewBox 比例及基础矢量属性。小型自包含矢量不占用网络传输队列。
序列化上限为 128 KiB、4096 个节点、128 层；单次光栅化最大 4096 边长、400 万像素。
外部图片、foreignObject、文字、滤镜及完整 SVG CSS 尚不支持；currentColor 当前使用 RGB
分量，显式 fill-opacity 等透明度继续由已有解码器处理。
CSS 长度支持有类型检查的 `calc()`、`min()`、`max()` 和 `clamp()`，包括标量乘除及混合
百分比；百分比在实际布局基准确定后求值。表达式最多 256 个节点、32 层，拒绝除零和
非有限值。`sv*`、`lv*`、`dv*` 单位在当前单一视口环境使用同一视口尺寸。
逻辑 padding/margin/inset 的 block/inline 及 start/end 别名按当前 horizontal-tb、LTR
布局映射，保留声明覆盖、important、继承和变量双值简写；RTL 和竖排映射尚未实现。
既有物理 `padding`/`margin` 含变量的四侧简写，仍可能在延迟解析时覆盖后续长属性，
这类混用的级联顺序尚未完整实现。
窗口缩放重新计算样式，更新视口单位及媒体规则，同时保留真实 DOM 和控件状态。
线性、径向和圆锥渐变使用有界光栅化及现有 Alpha 合成，支持 sRGB、linear-sRGB、Oklab、
透明色标、中点、裁剪、圆角和重复采样；重复色标不展开为无界列表。
Grid 接入独立的解析和布局路径，支持 `grid`/`inline-grid`、固定及分数轨道、`minmax()`、
有界 `repeat()`、固定最小轨道的 auto-fit/auto-fill、行列间距、数字网格线与跨度、隐式轨道
和双轴自动放置。Grid 项目的百分比 padding/margin 以所在区域的宽度为基准，拉伸尺寸
单独传递；保留真实 DOM、控件状态和行内网格的点击命中。每轴最多 256 轨道、4096 项目，
另有限制占位扫描和嵌套测量的预算；超出布局预算时保留 DOM，回退到普通内容流。
这仍是横向 LTR 的子集：命名网格线/区域、subgrid、grid/template 简写、完整 intrinsic
尺寸、基线和内容对齐算法尚未实现，不能据此宣称完整 CSS Grid 兼容。
`--live-layout` 验证原页面 SVG 下一页本身的可见布局和鼠标命中，不使用数字页码替代。

```sh
XJ380_BROWSER_HOST_OBJECTS=/tmp/xj380-browser-host python3 -m unittest discover -s tests -p 'test_browser*.py'
python3 tests/run_browser_forms_qemu.py --live-relay --require-live
python3 tests/run_browser_forms_qemu.py --live-layout --live-relay --require-live --artifact-dir out/browser-verification/layout
python3 tests/run_browser_forms_qemu.py --live-css --live-relay --require-live --artifact-dir out/browser-verification/css
python3 tests/run_browser_forms_qemu.py --live-grid --live-relay --require-live --artifact-dir out/browser-verification/grid
```

QEMU 回归另含由 JavaScript 创建的中文搜索表单、input/submit 监听器修改字段、委托点击
取消默认动作、location 导航、6 万个临时节点与循环监听器回收，以及触及 64 MiB 上限后
释放数据并继续操作 DOM。错误堆栈的内存不足路径另有逐次分配失败回归，验证对象保活
及临时缓冲区清理。真实百度只操作页面实际可见的控件，结果访问与翻页必须
实际成功；验证码、脚本异常和未完成的资源分别记录。默认报告、日志和截图保存在
`out/browser-verification/js`，原始临时工作目录也记录在结果中。

JavaScript 接入阶段（2026-11-02，QEMU 第 12/13 轮）：29 项主机回归和 50 项 QEMU 本地检查通过。真实入口为
`https://www.baidu.com/`，执行原站脚本跳转后，在页面可见输入框输入“星际工作室”并
通过页面按钮搜索，实际显示百度结果。QEMU 第 12 轮还通过结果链接打开了
`https://www.xingjisoft.com/`，但返回结果页时收到百度安全验证。
第 13 轮调整为先翻页：原生命中并点击原页面可见页码“2”，原链接包含中文查询和
`pn=10`；服务器将该请求重定向到 `wappass.baidu.com`，未取得第二页结果，也未继续
点击该页结果。因此严格实站验收仍为 FAIL，不能把不同轮次的单项成功合并为整链通过。
分轮报告、源码校验、日志和截图见 `out/browser-verification/js/runs`。
这两轮仍有裁剪和下一页 SVG 图标零宽问题，星际工作室正文当时也尚未完整显示。

后续布局修复排除了 Flex 中绝对定位/固定定位装饰的占位，并修复了未定高度下百分比图片
尺寸与列式 Flex 的高度确定性。星际工作室首页本来就包含完整 SSR 正文；先前正文被装饰
挤到屏外，百分比图片又造成内容高度反馈和页脚提前覆盖，并非必须执行 ES 模块才能显示。

布局修复阶段的 LAYOUT2 独立 QEMU 实测通过：30 项主机回归、50 项 QEMU 本地检查通过，
真实首页标题、介绍、作品与工作室正文均有可见的原生文本盒及截图。随后从百度真实首页
输入“星际工作室”搜索，点击原页面 15×15 的 SVG 下一页箭头中心，取得 `pn=10` 的第二页
不同结果，再点击原结果链接打开 `https://game.zol.com.cn/1102/11021571.html`，实际显示文章
标题和正文。该轮严格报告为 PASS、`target_complete=true`，详见
`out/browser-verification/layout/README.md`；失败的 LAYOUT1 原始证据单独保留。
该测试仍经上述测试专用 CONNECT 中转，guest 负责 TLS 验证；中转仅增加了原结果文章的
精确公开主机 `game.zol.com.cn`。部分脚本/静态资源仍可能超时或达到预算，页面的间距、
网格、渐变等布局仍有差异，本轮通过不代表完整 Web 平台兼容。

CSS 基础补齐阶段（2026-11-02）的 CSS2 独立 QEMU 实测通过：32 项主机回归、62 项
QEMU 本地检查通过，严格报告为 PASS、`target_complete=true`。原站首页在 1010×664
内容视口下使用 41.41px 标题、60.60px 左右留白及 600px 首屏最小高度，两个主按钮与
下方探索链接不再重叠；页脚逻辑间距和背景渐变的实际像素检查通过。
同一轮再次从百度真实首页输入中文，通过可见按钮搜索，点击原 SVG 下一页箭头取得
`pn=10` 的不同结果，并打开上述中关村在线文章，标题和正文可见。
证据见 `out/browser-verification/css/README.md`。CSS1 因四个离线渐变断言错误地将
默认 Oklab 插值当作 sRGB 而严格失败，原报告完整保留；CSS2 只修正测试色彩空间和
几何日志格式，浏览器二进制与 CSS1 相同。未修改原站 HTML、CSS 或响应。

CSS2 验收时尚未实现 CSS Grid 和 ES 模块加载，页脚/作品网格、部分文字裁剪及绝对定位盒宽度
仍有差异，例如首页底部装饰盒可超出视口。RTL/竖排逻辑属性、完整变量简写级联也仍有
上述限制。百度部分资源会达到数量预算或超时，文章第三方资源可能被测试中转的公开
主机白名单拒绝；正文可读和导航成功不代表所有资源均已成功加载。

Grid 阶段的 GRID1 独立 QEMU 实测通过（2026-11-02）：最终源码的 34 项主机回归及
67 项 QEMU 本地检查通过，严格报告为 PASS、`target_complete=true`。同一轮原站宽窗口
内容视口为 1010px，作品区两列各 430.40px、间距 28px，页脚四列各 195.20px、间距 36px。
测试另创建实际 614px 宽的原生窗口，核对 SDK 尺寸后以 600px 内容视口加载原站，
内容区宽 528px，作品改为单列、页脚改为两列各 252px，列间距 24px、行间距 32px。
工作室和合作方网格也检查了真实盒坐标、间距及不重叠，截图经目视复核。
相关的单行列式 Flex 交叉尺寸修复使 auto-width 主内容随窗口收缩，显式 min-width
仍可造成正常溢出；并未修改原站的 HTML/CSS 或响应。

随后恢复实际 1024px 宽窗口，完成同一轮百度中文搜索、原 SVG 下一页点击、`pn=10`
第二页及真实结果文章访问。日志、截图、675 份源文件校验和二进制校验见
`out/browser-verification/grid/README.md`。这仍是基础 Grid 支持；循环百分比行轨的最终
二次求值、Grid 静态项目 z-index 堆叠、命名区域、subgrid、完整 intrinsic/基线算法以及
ES 模块加载仍未完整实现，原有文字裁剪和资源预算限制也仍存在。
