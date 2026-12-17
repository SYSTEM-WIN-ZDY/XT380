# Node.js 24 Linux 兼容运行配置

本配置安装原版 **Node.js 24.22.3 / Linux x64 / glibc**，使用默认 V8 JIT。
二进制包、源码版本、SHA-256，以及独立用户态的 libstdc++、libgcc 包身份见
`tools/node_runtime.lock.json`。Node、npm 文件和上游 LICENSE 保留原样；运行库的包元数据和
GCC Runtime Library Exception 随镜像保留。它们没有链接进内核或 XAPI。

## 准备与镜像

在 Linux x86_64 构建主机执行：

```sh
python3 tools/node_runtime.py fetch
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja all -j8
IMAGE_NODE24=1 VDISK_IMAGE=out/XJ380-node24.img \
    VDISK_ROOT=/tmp/xj380-node24-root ./ninja -f build.ninja vdisk
```

`IMAGE_NODE24` 默认关闭，启用后公共系统 staging 同时覆盖原生镜像、完整镜像和安装器系统根。
`IMAGE_NODE24=1 ./ninja prepare` 也会准备固定包。普通镜像构建不会下载替代版本，缺包或哈希不符
会中止。Node 缓存默认在 `Bf/node-cache`，可用 `NODE_CACHEDIR` 指定；运行库缓存沿用
`XBPS_CACHEDIR`，默认在 `Bf/xbps-cache`。

安装目录为 `/usr/lib/nodejs/node-24`，`/usr/bin/node` 和 `node24` 都指向其中的原版二进制。
清单为 `/system/licenses/nodejs24/MANIFEST.json`。依赖校验复用镜像内的 ELF 解析器，检查解释器、
递归 `DT_NEEDED` 和符号版本；不使用主机 `ldd`、loader cache 或主机 Node 代替客体验证。

在兼容终端中执行：

```sh
node --version
node -e 'console.log("Node.js on XJ380")'
mkdir -p /tmp/node24-demo
node /apps/nodejs24/smoke.js /tmp/node24-demo
node /apps/nodejs24/http.js /tmp/node24-demo manual-demo
```

HTTP 示例监听 TCP 18080。请求返回 Node 版本、调用时传入的标记、路径和请求次数；请求
`/shutdown` 会向进程发送 SIGTERM，由 Node 信号处理器关闭服务后退出。
从 QEMU 主机访问时需要配置端口转发；下面的自动验收会设置独立的本机端口并检查真实响应。

## npm 纯 JavaScript 包

原版运行包自带 **npm 11.19.1**，`npm`、`npx` 保持上游脚本和内容不变。
原生镜像的终端运行包补充 `/usr/bin/env`（已有的独立 BusyBox）和 `/bin/sh`（已有的 Bash），
供 npm 的 shebang 和生命周期脚本使用。已有发行版提供的命令保持原路径；运行包校验同时检查
npm/npx 清单、`env` 和 `sh` 的客体 ELF 依赖。

在兼容终端的可写用户目录内执行，目标目录应当尚不存在：

```sh
/apps/busybox/busybox cp -R /apps/nodejs24/npm "$HOME/npm-demo"
cd "$HOME/npm-demo"
export XJ380_NPM_RUN_ID=manual-npm-demo
npm --version
npm install --save-exact is-number@7.0.0 picocolors@1.1.1 --no-audit --no-fund
npm run verify
```

示例检查两个安装包的实际行为和版本，并生成 `npm-result.json`。`preverify`、`verify`、
`postverify` 经 npm 和 `/bin/sh` 依次启动，顺序写入 `lifecycle.txt`。包分别使用 MIT 和 ISC
许可证；npm 安装时保留各自的 LICENSE，未将它们链接进内核或原生应用。

如果所在网络需要代理，可设置可从客体访问的 `HTTP_PROXY`、`HTTPS_PROXY`。
QEMU user networking 中主机回环地址对应 `10.0.2.2`；例如主机代理监听 7890 时：

```sh
export HTTPS_PROXY=http://10.0.2.2:7890
export HTTP_PROXY="$HTTPS_PROXY"
```

代理只提供 HTTP CONNECT 通道，registry 仍为 `https://registry.npmjs.org/`，不关闭 TLS 校验。
不需要代理时不设置这些变量；镜像没有内置测试环境的代理地址。

## 客体验收

### Express 项目

`/apps/nodejs24/express` 是固定 **Express 5.3.0** 的可复制示例，包含完整 lockfile，
不预装 `node_modules` 或 npm 缓存。锁定图有 65 个纯 JavaScript 依赖，均来自官方 HTTPS
registry，并带 SHA-512 SRI；60 个采用 MIT、4 个采用 ISC、1 个采用 BSD-3-Clause。
安装后的各包许可证随包保留，没有将这些依赖链接进内核或原生应用。
包身份可查 [Express 官方元数据](https://registry.npmjs.org/express/5.3.0)。

在兼容终端的可写用户目录执行：

```sh
/apps/busybox/busybox cp -R /apps/nodejs24/express "$HOME/express-demo"
cd "$HOME/express-demo"
export XJ380_EXPRESS_TOKEN=manual-express
export XJ380_EXPRESS_OUTPUT="$PWD" PORT=18080
npm install --no-audit --no-fund
npm run verify
npm run start
```

`npm run start` 依次执行 `prestart`、Express 服务和 `poststart`。服务保持默认 JIT，监听
TCP 18080。`GET /health` 返回版本及本次标记；`/api/items/:id?q=...` 演示异步路由，
`POST /api/echo` 处理 JSON 并异步写入、重命名文件，`/assets/` 提供静态文件。
发送 `POST /shutdown` 并设置 `X-XJ380-Probe: manual-express` 可正常关闭，随后运行 `poststart`。
上节的代理配置同样适用，证书校验保持开启。

完整验收命令如下，证据目录必须尚未使用：

```sh
python3 tests/run_express_qemu.py --artifact-dir /tmp/xj380-express24-check-1cpu \
    --cpus 1 --timeout 2400 --gui-regression
python3 tests/run_express_qemu.py --artifact-dir /tmp/xj380-express24-check-4cpu \
    --cpus 4 --timeout 1200 --gui-regression
```

需要代理时增加 `--proxy-url http://10.0.2.2:7890`。每轮在客体的全新项目和独立空缓存中
运行真实 `npm install`，检查全部 65 个 tarball 的 `GET 200 ... (cache miss)`、安装版本、
lockfile/SRI、许可证和生命周期日志。主机只生成固定 lockfile，不预装或注入依赖。
19 次真实 Express HTTP 请求覆盖并发路由、中文 JSON、HEAD、ETag/304、Range/206、
139264 字节静态文件、异步错误、无效 JSON、404 和正常关闭。主客体记录必须逐请求吻合。
随后在同一端口立即启动原有 Node HTTP 示例，再运行九次请求和桌面回归；同时复验原有的
两包联网安装、DNS/HTTPS、npm 生命周期和已实际执行的 TurboFan 优化记录。

本轮兼容修复包括 Linux `mkdir/mkdirat` 只创建末级目录并准确返回缺父目录的 `ENOENT`，
初始参数/环境字符串按地址正序连续排列，防止 npm 设置进程标题时覆盖环境；以及实际应用
`SO_REUSEADDR`，供服务关闭后立即重新监听。
零字节 `write/writev` 接受空指针并保留 FD 校验，供 Node 流发送最后的空写入；
eventfd 的最小写入长度校验保持独立。网络提供者通过独立的可选注册入口扩展，旧的
模块结构布局保持不变；其他 socket 选项仍沿用原有兼容行为。用户指针复制、PCB 选项修改
及网络核心锁分别受测试约束，不在自旋锁或关闭调度时阻塞。

FD 后端使用与 Java 会话统一的生命周期注册表，共享偏移和 `F_SETFL` 状态，
`FD_CLOEXEC` 保持描述符独立；原有独立 `fd_position` 模块已替换。历史 Node/npm 分支保留。

### npm ci 与连续重启

`tests/run_npm_project_qemu.py` 在一次开机内运行完整项目验收。首次在独立空缓存、没有
`node_modules` 的目录执行 `npm ci`，逐一检查 65 个官方 HTTPS tarball 的下载和 SHA-512。
随后在 `node_modules` 写入哨兵文件，使用 `npm ci --offline` 从客体自己的缓存重新安装，
检查旧目录被清理、lockfile 字节不变，并再次执行 `npm run verify`。

```sh
python3 tests/run_npm_project_qemu.py --artifact-dir /tmp/xj380-npm-ci-1cpu \
    --cpus 1 --timeout 3600 --gui-regression
python3 tests/run_npm_project_qemu.py --artifact-dir /tmp/xj380-npm-ci-4cpu \
    --cpus 4 --timeout 3000 --gui-regression
```

需要代理时增加 `--proxy-url http://10.0.2.2:7890`。默认连续执行三次 `npm run start`，
每次使用新的标记和进程，立即复用 TCP 18080。每轮原有的 19 个 HTTP 用例外，增加
64 次、最多 8 路并发的异步路由请求，共 249 次 Express 请求；每个响应都必须收到服务端
关闭连接，且与客体记录的 `finish`、`close` 和状态码吻合。`prestart`、服务和 `poststart`
必须依次完成，不能只检查响应体或端口曾经打开。

服务记录到测试父 shell 为止的进程祖先链。`npm run` 返回后，独立 Node 观察进程读取
`/proc`，确认该链中的 npm、脚本 shell 和服务进程均已回收，且同一个父 shell 的文件描述符
集合不增长。记录每次的物理空闲内存、Node 内存和活动资源；这些有限次数的采样不作为
“没有内存泄漏”的证明。此后仍在同一端口运行原有 Node HTTP 和桌面回归，并检查实际完成
的 TurboFan 优化、DNS/HTTPS 和两包 npm 生命周期。

证据目录保留每轮响应、客体输出、资源采样、QEMU 命令、串口日志、截图和最终 `result.json`。
脚本不会在失败后重启继续拼接通过结果，也不会在主机上预安装依赖。

验收客户端在一次开机内使用互不重复的本机 TCP 源端口。抓包曾确认六条超时连接都复用了
约 93 秒前的四元组，命中仍保留的 `TIME_WAIT`；当前 lwIP 的保留期为两倍 MSL，即 120 秒。
独立源端口使每次请求都建立新的 TCP 连接，仍保持每轮 83 个请求和最多 8 路并发，实际连接和
HTTP 错误直接导致失败。源端口记录保存在 `boot/http-source-ports.json`。客体的 TCP 参数保持
默认值，Node/npm 的联网安装也使用原来的网络路径和证书校验。

桌面检查等待控制中心的标题和设置侧栏实际绘制完成；进程名出现或全白的初始画面不能作为
界面可用的证据。资源报告中的物理空闲内存来自页帧分配器；`process.memoryUsage().rss` 沿用
当前 procfs 的兼容估算，不能据此判断真实驻留内存或内存泄漏。

2026-11-17 的连续验收已通过：1 核和 4 核均在单次开机内完成冷缓存安装、离线重装、两次
依赖校验、三轮 `npm run start` 及 249 次 Express 请求，随后仍在同一端口完成九次原有 Node
HTTP 请求。两组使用相同内核、网络模块和原版 Node 二进制；各有 65 份缓存内容通过独立
SHA-512 校验。每轮 npm/服务进程均已回收，父 shell 的 FD 集合保持 `[0, 1, 2, 255]`，
物理空闲内存的四次采样均为 `1952744 KiB`。这不是长期压力测试。

4 核验收使用 258 个互不重复的客户端源端口，并通过终端与控制中心回归。1 核首次桌面
截图取样过早，另用同一内核、网络模块和 Node 运行包进行了一次 HTTP 与桌面并行补验，
确认控制中心完成绘制并能切换到控制台页；安装和三轮 Express 的单次开机证据保持独立。
最终相关回归共 44 项通过，失败对照和 TCP 抓包也随报告保留。

本地交付为 `out/XJ380-node24-ci.img` 与 `out/npm-project24/acceptance.json`。镜像采用
640 MiB ext4 根分区和 64 MiB ESP，未写入测试账户、Express 已安装依赖或用户 npm 缓存；
内核、模块、原版 Node/npm 与项目 lockfile 均已从镜像读回比对，并通过 ext4 和 GPT 检查。
`worker_threads`、`fs.watch`、native addon 及长期运行尚待专项验收。

```sh
python3 tests/run_node_qemu.py --artifact-dir /tmp/xj380-node24-check-1cpu \
    --cpus 1 --timeout 300 --gui-regression
python3 tests/run_node_qemu.py --artifact-dir /tmp/xj380-node24-check-4cpu \
    --cpus 4 --timeout 300 --gui-regression
```

测试使用独立 ext4 镜像、生产登录、桌面和 busyterm。它不会覆盖共享 `XJ380.img`、
`serial.log` 或真实账户。Node 通过实际 Bash 会话运行，stdout/stderr、状态和测试文件在 QEMU
退出后从客体磁盘读回。目录中保留镜像、串口日志、截图、HTTP 响应和 `result.json`。

检查内容：

- 原版 Node 版本及各程序退出码。
- 默认参数执行脚本，检查计算、Promise、定时器、异步 UTF-8 文件读写、安全随机数和 SHA-256。
- 再以只增加 `--trace-opt --trace-deopt` 的参数执行同一脚本，要求实际运行的 `xj380HotLoop`
  出现完成优化记录。仅标记、排队、开始编译或其他方法不能通过。
- 主机通过 QEMU 转发向客体发起八个请求，最多四个并发，再请求关闭服务。九个响应的随机标记、
  路径、版本和计数必须正确，客体退出码及保存的最终计数也必须吻合。
- `--gui-regression` 在 HTTP 仍运行时，通过正常终端菜单和键盘命令启动第二个 busyterm，
  打开控制中心，然后继续请求并关闭 HTTP 服务。

测试入口不设置 `--jitless`、`--single-threaded`、自定义堆上限或全局 preload，也没有给用户应用
设置单实例或启动频率限制。测试 `.bashrc` 的一次执行标记只防止第二个验证终端覆盖本轮结果。

npm 验收同时运行上述 Node、JIT、HTTP 和桌面回归：

```sh
python3 tests/run_npm_qemu.py --artifact-dir /tmp/xj380-npm24-check-1cpu \
    --cpus 1 --timeout 600 --gui-regression
python3 tests/run_npm_qemu.py --artifact-dir /tmp/xj380-npm24-check-4cpu \
    --cpus 4 --timeout 600 --gui-regression
```

需要代理的环境给命令增加 `--proxy-url http://10.0.2.2:7890`。验收额外要求：

- `npm --version`、网络探针、安装、`npm run verify` 的退出码均为 0。
- libc `dns.lookup` 和 c-ares `dns.resolve4` 均成功，HTTPS 返回 200 且 `socket.authorized` 为 true。
  代理模式仅为网络探针使用 Node 自带的 `--use-env-proxy`；默认 V8 JIT 保持启用。
- 项目初始没有 `node_modules`、lockfile 或 npm 缓存。安装从官方 registry 获取两个固定版本，
  每个 tarball 都必须有对应的 `GET 200 ... (cache miss)` 日志。
- 读回客体生成的 lockfile，逐包校验版本、官方 URL 和预先核对的 SHA-512 SRI；检查实际包 API、
  三个生命周期阶段的顺序、完整 stdout 和本次运行的随机标记。安装日志允许正常的 npm notice。

包身份来源为官方 registry 的
[is-number 7.0.0](https://registry.npmjs.org/is-number/7.0.0) 和
[picocolors 1.1.1](https://registry.npmjs.org/picocolors/1.1.1) 元数据。验收不会在主机预装包、
预填 npm 缓存、提供 registry 替身或用主机 Node 输出代替客体结果。

## 内核适配与范围

本轮根据客体实际失败修复了 eventfd/eventfd2、低地址 mmap 提示及固定匿名映射的懒分配、
statx 的 AT_EMPTY_PATH、accept4，以及当前线程/进程的 SCHED_OTHER 调度查询。
epoll 等待持有 FD 操作引用，使用观察列表的值快照；VFS 回调、用户复制和内存申请均在观察列表
自旋锁外进行。现有 VFS 通过短周期休眠后重查就绪状态，没有改变模块回调 ABI。

后续 npm 验收补齐了 Linux 客体 `uname` 身份（静态 glibc 要求至少 3.2），以及子进程成为僵尸后
向当前 Linux 父进程发送 `SIGCHLD`。父进程通过进程列表锁保留，IPC 分配失败仍能发送信号；
原生父进程的通知方式保持不变。

fork/dup 的可定位文件共享私有的文件偏移状态。读、写、向量 I/O、目录遍历、lseek、sendfile、
copy_file_range 使用可抢占的偏移事务；pwrite 保留原偏移。双文件事务同时取得两个偏移的所有权，
不会持有一个偏移等待另一个。FD 操作引用保留句柄和状态，线程完全离开 CPU 后，回收路径清理
其遗留偏移所有权，再释放引用及 TCB。FD 结构和文件系统/模块回调 ABI 没有改变。
fork 在短锁内捕获一组 FD 操作引用，再在创建者自旋锁外复制描述符，失败时回收所有准备对象。

这不是完整 Linux ABI 或完整 npm 生态验收。io_uring、pwritev 仍允许 libuv 使用 ENOSYS 回退；
文件监听的后续进展见文末；临时 epoll 信号掩码、完整边沿触发语义、第三方包安装钩子、
原生扩展、大型工程和长期内存压力需要后续分别验证。
现有 madvise 尚未提供完整页面丢弃/回收语义，本轮没有扩大其能力。

## 主机回归

```sh
PYTHONPATH=tests python3 -m unittest test_node_runtime test_node_qemu test_eventfd test_epoll test_mmap_hint \
    test_statx test_accept4 test_linux_abi test_elf_loader test_fd_lifetime test_npm_qemu \
    test_process_exit_lifetime test_newfstatat test_message_queue \
    test_thread_preparation test_scheduler_sleep_wake test_terminal_runtime test_file_io_scope \
    test_linux_trace test_jdk_runtime test_jdk_qemu -v
```

新增 syscall 测试执行生产实现，并使用 ASan/UBSan 的受控内存、锁和 FD 适配器检查并发、
计数溢出、无效用户指针、地址冲突、非阻塞标志发布和错误清理。

## 验收记录（2026-11-16）

隔离构建以父仓库 `2595452c`、内核 `3a91d38` 为基线，加上本轮 Node 适配完成验证。
单核、四核使用同一内核，SHA-256 为
`ec5b26a27d6c2e757d1f7883fc5077d47c30b62bde32983a518a3fd492da4ba1`。
原版 Node 二进制 SHA-256 为
`a7ec1b37e6ff9d187e4198c5b6df9a4eb1c74dd31804fb3bac55cc4ceca1ac01`。

| 配置 | 默认脚本与异步 I/O | 已执行函数的 TurboFan 优化记录 | 宿主到客体 HTTP | HTTP 运行时桌面回归 |
| --- | --- | --- | --- | --- |
| 单核 | PASS，stderr 为空 | PASS | 九个响应及退出均通过 | 第二个 busyterm、控制中心正常 |
| 四核 | PASS，stderr 为空 | PASS | 九个响应及退出均通过 | 第二个 busyterm、控制中心正常 |

同一内核另通过四核 OpenJDK 17 mixed mode、HelloWorld 及 C1/C2 JIT 回归。
发布镜像的 GPT 和 ext4 检查通过，读回的 Node、内核及依赖闭包与验收一致，且没有测试账户。
本轮没有进行性能测量或长期服务器压力验收。

新增十项主机回归通过。较宽的原有测试组中，两个启动画面的源码字面量断言和构建保护测试的
四个失败均已在未修改 HEAD 上复现：后者的临时项目未复制生成器需要的 `gen_i18n` 模块。
这些既有失败与本轮成功的 `ninja all`、Node 和 JDK 客体验收分别记录。

### npm 验收补充（2026-11-16）

以已验证的 Node 本地提交（父仓库 `3981ea62`、内核 `41a3a7a`）为基线，在独立工作目录完成。
单核、四核均通过空缓存的两个包联网安装、三个 `npm run` 阶段、完整输出和 lockfile/SRI 核对，
并通过默认 JIT、九次 HTTP 请求、第二个 busyterm 和控制中心回归，普通程序 stderr 为空。
本次网络必须使用现有主机的 HTTP CONNECT 代理：主机和客体的直连均超时，未将该环境问题
改为内核 DNS 特例或关闭证书验证。两条 DNS API 使用镜像默认的 `223.5.5.5`，HTTPS 证书验证通过。

两种 CPU 配置的内核 SHA-256 均为
`4bb935c917d52ebb66095b50b93852e1ca7bc556135053064450ba4f66c85e10`，
原版 Node 二进制哈希与前述记录一致。干净发布镜像为 `out/XJ380-node24-npm.img`，
汇总证据在 `out/npm24/acceptance.json`，不包含测试账户或预装的测试依赖。

44 项相关主机回归及 3 项消息队列回归通过，包含生产代码的共享偏移、并发写入、定位 I/O、
fork 快照、FD 关闭/复用、分配失败、遗留所有者清理和子进程通知的 ASan/UBSan 检查。
另检查的旧 VFS/procfs 提取式测试缺少 WSOD 所需的任务类型/声明，在未修改的 Node 基线上
同样不能编译；基线日志和新增 API 的测试适配随诊断记录保留。
合入共享工作区并保留已有的 WSOD 测试适配后，完整 `ninja all` 成功，另通过 20 项相关回归和
12 项 VFS/卸载回归；未覆盖共享 `XJ380.img` 或改动其他任务的代码。
合并后的主工作区也通过四核完整 QEMU 验收，内核 SHA-256 为
`895a40042acd862298371fb8e2a7cb13710a6fc001618d6fefec560aa341bbc5`，
证据保存在 `out/npm24/integrated-4cpu`。该构建包含主工作区已有的并行修改，独立发布镜像仍使用
上面单核、四核共同验收的固定分支内核。

### Express 验收补充（2026-11-17）

Express 5.3.0 的 65 个包全部在客体内从空缓存联网安装，逐个读取 npm 缓存中的实际
tarball 核对 SHA-512，与 lockfile 的 SRI 全部一致。安装、依赖核对、prestart/start/poststart
及 19 次 Express HTTP 请求均通过，服务保持默认 JIT；随后验证原有 Node HTTP 和桌面功能。

四核在一次启动中通过全部流程，包括关闭 Express 后同端口立即启动 Node HTTP、九次请求、
第二终端和控制中心。单核冷安装成功但耗时约 15 分钟，初轮整体验收触及时限；保留原始
失败记录和同一客体磁盘，分三次启动完成安装、Express 生命周期与 19 次请求、基础 HTTP
与桌面回归。分段过程中未在主机安装或注入依赖，安装日志与缓存保持原样。单核 TCG 建议
给完整脚本至少 2400 秒；本次单核记录属于分段验收。

修复末级 mkdir/ENOENT、参数字符串布局、SO_REUSEADDR 和零字节 write/writev；
大静态响应的 finish 事件已由缺失变为完整的 19 次。HTTP 客户端保留连接至服务端 EOF，
登录自动化等待实际密码控件出现，服务只在真实 listening 事件后报告就绪。
统一 FD 后端另通过四核独立 npm 生命周期、完整 stdout、JIT、HTTP 和桌面交叉验收。

主工作区完整构建通过，相关主机检查通过 24 项，VFS/卸载/procfs 通过 20 项；
隔离代码快照通过 68 项主机回归，包含生产实现的 ASan/UBSan 检查。另一个 ext4 根挂接
提取式测试的旧 mock 缺少 WriteStorage/storage_size；所测 VFS 函数与 Express 修改前
逐字节相同，该既有夹具问题单独记录在汇总证据中。

发布镜像 out/XJ380-node24-express.img 由主工作区构建，包含工作区已有的其他独立改动；
内核 SHA-256 为 `798528e7f7988af18047b86abb6eba466769a7a437e0c1cc5ce6bc29a70dd3b0`，
网络模块 SHA-256 为 `6114ddb32e3ffcb313febc0a277bb2901ee375c0a500ff9fe298855d3f08d698`，
两者与单核、四核验收一致。原版 Node/npm 保持不变，镜像不含测试账户、预装 Express
依赖或 npm 缓存。GPT、ext4、运行库及镜像读回检查通过，汇总在 out/express24/acceptance.json。
联网验收使用现有 HTTP CONNECT 代理，TLS 证书验证保持开启。

### 连续 npm ci 与服务回收补充（2026-11-17）

后续在单核、四核各自的一次 QEMU 启动中通过 Express 的 65 包冷缓存 `npm ci`、
删除 node_modules 后的离线重装、三次 `npm start` 启停及每次 83 个宿主 HTTP 请求。
每种配置合计 249 次 Express 请求及 9 次原版 Node HTTP 请求；旧服务及 npm 进程全部回收，
等待中的 shell 描述符保持一致。单核 GUI 的实际绘制和页面交互另在相同二进制上补验。
物理空闲页的有限样本没有持续增长的占用；procfs RSS 仍是估计值，不据此声称不存在内存泄漏。

这轮固定分支内核 SHA-256 为
`7956956086a3b8e1fe99432a64a6aefe5b96a54c86b1cf803d466a8275ddb464`，
干净镜像为 `out/XJ380-node24-ci.img`，汇总在 `out/npm-project24/acceptance.json`。
验收客户端为同一次启动分配新的 TCP 源端口，避免重用尚处于 TIME_WAIT 的四元组；
未修改客体 TCP 超时或重试失败的 HTTP 请求。

## 文件监听与自动重启的复现方法

`resources/nodejs24/development/project` 使用原版 Express 5.3.0、nodemon 3.1.14 和提交的
lockfile。Linux 正常安装 91 个 JavaScript 包，Darwin 专用的可选 fsevents 自动跳过；
保留 MIT、ISC、BSD-3-Clause、BlueOak-1.0.0 许可证，没有新增内核链接库。

```sh
python3 tests/run_node_development_qemu.py --artifact-dir /tmp/node-development-4cpu \
    --cpus 4 --timeout 1800 --gui-regression --proxy-url http://10.0.2.2:7890
python3 tests/run_node_development_qemu.py --artifact-dir /tmp/node-development-1cpu \
    --cpus 1 --timeout 3600 --gui-regression --proxy-url http://10.0.2.2:7890
```

代理地址是本次环境已有的 HTTP CONNECT 代理，其他环境按实际网络调整或省略。
TLS 验证始终开启。选择全新的证据目录；脚本创建独立镜像，不覆盖共享 XJ380.img。
每次运行都在客体空缓存中执行 `npm ci`，逐一核对 91 次冷下载和实际 tarball 的 SHA-512。
先验证 worker_threads、SharedArrayBuffer/Atomics、原生 fs.watch、子进程管道和 fork IPC，
随后只启动一次 `npm run dev`，由未修改的 nodemon 根据八次文件操作自动重启服务。

覆盖写入中文内容、原子替换、创建/重命名/删除文件及嵌套目录中的相同操作。
每代服务由宿主并发检查 8 个 HTTP 响应，再发送一次推进请求，合计 81 次；
控制器只修改源文件并等待结果，不手动重启服务。检查 9 个不同的服务 PID、旧进程回收、
关闭完成、npm/nodemon 父进程不变及其描述符数量。最后关闭整个进程树，再运行基础 HTTP
和第二终端、控制中心的 GUI 回归。服务和 worker 的 execArgv 为空，NODE_OPTIONS 未设置；
另用优化跟踪探针确认执行函数的 TurboFan 编译，保持原版默认 JIT。

新增的 Linux inotify 后端及 VFS 命名空间事件是第一方实现，详见
[Linux inotify 支持范围](../OpenXJ380/docs/LINUX_INOTIFY.md)。没有使用 chokidar 轮询回退。
当前事件子集不能等同于完整 Linux inotify：元数据属性、打开/访问/关闭、成功卸载通知、
最后一个硬链接的寿命及旧 FAT 重命名路径仍需分别实现或验证。

### 故障现场与修复

| 实际失败 | 修复 |
| --- | --- |
| fs.watch 的 inotify_init1 返回 ENOSYS | 实现四个 inotify syscall、匿名流队列及 VFS 事件发布。 |
| 第一次 nodemon 重启卡住，两个 CPU 分别持有 Unix 两端的锁 | poll 先保留 peer 引用并释放本端锁，再单独查看 peer；关闭同样避免反向嵌套锁。 |
| fork 子进程 process.send 报 EPIPE | 套接字的 F_GETFL 正确报告 O_RDWR，让 libuv 将管道识别为可读写。 |
| 通道中已有数据却仍阻塞 | SOCK_STREAM 的 sendto/recvfrom 进入流环形缓冲路径，保留非阻塞语义。 |
| 子进程退出 0，父进程却没有 close/EOF | Unix 关闭只检查 close 回调；不再要求本地传输提供 DNS 和 IP 配置回调。 |
| 静态 BusyBox ps 只有表头，nodemon 无法查进程树 | procfs 私有进程节点在发布前取得非零 inode。 |
| 八次重启成功，但最后一代没有关闭完成记录 | 测试服务将 SIGINT/SIGTERM 汇入同一个幂等关闭过程，适配 nodemon 的正常退出流程。 |

套接字双端引用在各自锁外释放，分配/FD 安装失败遵守实现对象只回收一次的约定；
进程、FD、VFS 与模块公开结构布局均未改变。主机检查执行实际生产代码，覆盖双向 poll、
同时关闭、关闭与 poll 竞争、分配失败及引用回收，并用 ASan/UBSan 检查内存错误。
对应失败记录和完整验收结果保存在 `out/node-development24`，单个特性探针通过不代表整个项目通过。

### 开发项目最终验收（2026-11-17）

原版 Node.js 24.22.3 / npm 11.19.1、Express 5.3.0、nodemon 3.1.14 在以下配置全部通过。
开发项目在每种配置各自的一次 QEMU 启动中：从空缓存安装 91 包，核对实际缓存 tarball 的 SHA-512，
只执行一次 npm run dev，完成 8 次原生监听触发的自动重启。没有包补丁或轮询回退。
单核完成项目流程后，桌面自动化点偏而超时；保留原始失败，并在相同内核和 Node 二进制上
另启动一次，补验完整基础 HTTP、第二终端及控制中心。冷安装及开发循环没有拆分。

| 配置 | 冷安装与 SRI | 自动重启 | 项目 HTTP / 基础 HTTP | 关闭与进程回收 | 第二终端、控制中心 |
| --- | --- | --- | --- | --- | --- |
| 隔离单核 | PASS，91 包 | 8 次 | 81 / 9（基础 HTTP 另启动） | PASS | PASS，另启动 |
| 隔离四核 | PASS，91 包 | 8 次 | 81 / 9 | PASS | PASS |
| 共享工作区四核 | PASS，91 包 | 8 次 | 81 / 9 | PASS | PASS |

每代运行默认 JIT 和 worker，宿主独立并发检查新代码，9 个不同的服务 PID 均正常关闭并回收。
npm/nodemon 的父进程保持不变，描述符数量没有随重启增加，最终控制器及 shell 描述符恢复。
SharedArrayBuffer/Atomics、MessageChannel、worker 错误/退出/terminate、原生 fs.watch 和
fork IPC 的中文消息往返另有专项检查；优化探针记录实际执行函数的 TurboFan 编译。
桌面回归在基础 Node HTTP 活动期间验证实际界面绘制及输入，没有限制应用启动次数。

隔离单核与四核使用同一内核，SHA-256 为
`67b01f2947a98f1244096eabe16615db47d424ec3a7b0445bcd28946e70167de`；
共享工作区包含其他并行改动，其验收内核 SHA-256 为
`e59e8f3eadc5998047ffbdba899437d1d0d46ba4909d7c2f6eb696f5f34c0ea2`。
内核代码提交为 `9deff48a`，产品代码及验收工具提交为 `ddb9bccb`，保存在本地
`codex/node24-devwatch` 分支。共享工作区采用增量合并，保留原有独立修改。

干净镜像 `out/XJ380-node24-development.img` 使用两种 CPU 共同验证的隔离内核，
SHA-256 为 `4888bffe0ae6f1ee215ce6e8c55718da38c773e05701a4ed0da2c67b40f0a9b2`。
GPT、ext4、Node 运行库、模块及项目源码读回检查通过；没有测试账户、预装项目依赖或用户 npm 缓存。
完整构建和 41 项相关主机回归通过，汇总、原始客体结果、宿主 HTTP 响应及失败对照保存在
`out/node-development24/acceptance.json` 及相邻目录。单核 TCG 的冷安装明显较慢，使用上文
3600 秒的等待上限；这组运行用于正确性验收，不作为性能测量。

以上完成了文件监听和自动重启阶段；有限资源样本不代表不存在长期内存泄漏。
打包工具链、原生扩展、长期负载和完整 Linux inotify 语义仍需独立推进。

## TypeScript 项目与 Neutrino

`resources/nodejs24/typescript/project` 是可独立使用的任务管理 HTTP 服务，固定 Express 5.3.0、
TypeScript 5.9.3 和对应类型声明。仓库串行处理写操作，以临时文件加 rename 发布完整 JSON；
接口支持中文任务、创建、查询、状态流转、删除和输入校验。测试通过 Node 标准测试运行器执行
编译后的文件，并创建真实的回环 HTTP 服务。服务直接运行 `tsc` 生成的 JavaScript。

```sh
/apps/busybox/busybox cp -R /apps/nodejs24/typescript/project "$HOME/typescript-service"
cd "$HOME/typescript-service"
npm ci --no-audit --no-fund
npm run build
npm test
npm start
```

默认监听 18080；`PORT`、`DATA_DIR`、`SERVICE_INSTANCE` 分别控制端口、数据目录和实例标记。
`GET /health`、`GET /tasks`、`POST /tasks`、`PATCH /tasks/:id` 和 `DELETE /tasks/:id` 提供接口。
任务状态依次为 todo、doing、done，服务重启后读取同一数据文件。原版 Node 默认开启 JIT，
没有 TypeScript 直接执行替代、预编译产物、预装 node_modules 或预填 npm 缓存。

项目的开发依赖同时固定原版 `@xingjisoft/neutrino` 0.7.0，全部依赖共 89 包：82 个 MIT、
2 个 Apache-2.0、4 个 ISC、1 个 BSD-3-Clause。软件包独立安装在 Linux 用户空间，没有链接入
内核或原生应用。npm 安装保留包内许可证；lockfile 记录官方 registry 的 HTTPS tarball 和 SRI。
Neutrino 发布包包含发行 JavaScript，未包含其完整 TypeScript 源码和上游测试套件；本项目的
`npm run build`、`npm test` 针对任务服务，不能当作 Neutrino 源码编译或上游测试通过的证据。

```sh
npm run neutrino -- --help
NEUTRINO_HOME="$HOME/neutrino-demo" npm run neutrino:serve -- --port 8765
```

`neutrino:serve` 调用原版 `neutrino background run --no-tray`，直接运行带鉴权的 Web 服务。
普通 `npm run neutrino:web -- --port 8765` 使用上游的分离子进程启动器，等待上限固定为 12 秒；
首次单核、四核运行报后台服务不可达。改用直接服务命令后，后台日志暴露了实际兼容错误：
`uv_interface_addresses returned Unknown system error 97`。glibc 的 `getifaddrs()` 使用
`AF_NETLINK` 查询网卡，原兼容层拒绝该地址族；这不是单凭启动超时就能判定的性能问题。
本阶段补齐查询后端后验收直接服务命令，同时保留所有原始失败记录。
该阶段修复后的四核定向复测中，普通 `neutrino web` 仍报后台服务不可达，没有后台状态文件；
当时尚未通过，不能仅凭它具有 12 秒上限就认定剩余故障全部属于模拟器性能。本节的历史验收使用
上面的原版 `background run` 命令；合并后的官方分离启动器修复与验收见下文。
没有修改 Neutrino 包、关闭登录鉴权或关闭 JIT。`NEUTRINO_HOME` 将配置与测试数据放在专属目录。
默认登录密码是上游默认值 114514；验收只访问临时镜像的本机转发端口。

```sh
python3 tests/run_typescript_qemu.py --artifact-dir /tmp/typescript-4cpu \
    --cpus 4 --timeout 3600 --gui-regression --proxy-url http://10.0.2.2:7890
python3 tests/run_typescript_qemu.py --artifact-dir /tmp/typescript-1cpu \
    --cpus 1 --timeout 3600 --gui-regression --proxy-url http://10.0.2.2:7890
```

每种 CPU 配置使用一次完整启动和独立空缓存，真实运行 `npm ci`、`npm run build`、`npm test`。
验收读取全部 89 个实际缓存 tarball，核对 SHA-512、安装版本及 lockfile 字节；15 个编译产物的
SHA-256 与原版 Node/TypeScript 的宿主对照一致。两次 `npm start` 共接受 42 个宿主 HTTP 请求，
包括并发读取、中文数据、合法和非法状态转换、删除及跨重启持久化。旧服务和 npm 进程须回收，
控制器与等待 shell 的文件描述符须恢复基线。

Neutrino 验收独立启动发行 CLI，检查帮助命令、原版 Web 资源的完整字节、未登录访问拒绝、
错误密码拒绝、登录会话、配置写入和读回、带管理令牌的 ping 与正常停止。安装后的全部 Neutrino
文件逐一与通过 SRI 校验的原版 tarball 比对。随后继续基础 Node HTTP、实际 TurboFan 优化记录、
第二终端和控制中心回归。本阶段没有配置模型密钥，不将 Web 启动成功描述为模型推理或代理任务通过。

### 网卡枚举兼容修复

`OpenXJ380/driver/fs/vfs/rtnetlink.cpp` 实现只读的 `NETLINK_ROUTE` 本地端点，支持
`RTM_GETLINK`、`RTM_GETADDR` dump、Linux UAPI 对齐、序号、端口号和多消息结束标记。
回环地址由本地网络约定提供，Ethernet 名称、MAC、MTU、IPv4/掩码及就绪 IPv6 地址取自网络模块
已有的 `socket_get_netinfo()` 快照。没有导入 glibc/Linux 实现，也没有扩展网络模块的 ABI 结构。
系统调用在安全复制用户地址后按地址族校验长度，接受 12 字节的 `sockaddr_nl`；原有 Internet
地址下限保持 16 字节。socketfs 单独处理该后端的接收标记，避免 `O_RDWR` 被解释为 `MSG_PEEK`。

每个端点最多排队 8 个 2048 字节应答，分配、释放和网络快照都在自旋锁外完成。未知或修改请求返回
明确错误；尚未提供路由表查询、路由修改、组播订阅或自选用户端口。现有 provider ABI 不能回传
`MSG_TRUNC`，因此过短接收返回 `EMSGSIZE` 并保留完整应答。这是满足实际网卡查询的兼容子集。

`tests/test_rtnetlink.py` 将生产实现与宿主 Linux UAPI 头一起编译，在 ASan/UBSan 下检查 dump
属性、IPv4/IPv6、错误请求、短缓冲区、peek、队列上限、分配及 FD 安装失败、双生产者和双消费者
并发以及最终零剩余分配。QEMU 在冷安装前用原版 Node 连续执行 33 次 `os.networkInterfaces()`，
校验实际 QEMU 网卡的地址、掩码、MAC，并要求文件描述符恢复基线。

### TypeScript 验收结果（2026-11-17）

单核和四核均在一次启动内完成全部项目、Neutrino Web、基础 Node 和 GUI 回归，使用原版
Node 24.22.3、npm 11.19.1，保留默认 JIT。联网安装经显式指定的 HTTP CONNECT 代理进行，
HTTPS 证书验证保持开启；每组镜像开始时没有项目依赖、编译产物和 npm 缓存。

| 验收项 | 单核 TCG | 四核 TCG |
| --- | --- | --- |
| `npm ci` 冷下载、实际缓存 SRI、版本/许可证核对 | 89/89 | 89/89 |
| `npm run build`，与宿主对照一致的编译产物 | 15/15 | 15/15 |
| `npm test`，无失败或跳过 | 4/4 | 4/4 |
| 两轮 `npm start` 的 HTTP 请求及跨重启持久化 | 42/42 | 42/42 |
| 原版 Neutrino Web、鉴权、配置和正常停止 | 10/10 | 10/10 |
| 安装的 Neutrino 文件与官方 tarball 完整字节一致 | 236/236 | 236/236 |
| `os.networkInterfaces()` 查询及 FD 恢复 | 33/33 | 33/33 |
| 基础 Node HTTP、已完成 TurboFan 优化 | 9/9、2 条 | 9/9、2 条 |
| 服务/npm 子进程回收、控制器和 shell FD 恢复 | 通过 | 通过 |
| HTTP 活动期间第二终端、控制中心绘制与输入 | 通过 | 通过 |

汇总在 `out/typescript24/acceptance.json`，完整报告分别为
`out/typescript24/qemu-1cpu/result.json`、`out/typescript24/qemu-4cpu/result.json`；
同目录保存串口、截图、npm 日志、实际编译产物和证据文件 SHA-256。`history/` 保留原始失败、
中断及普通 `neutrino web` 未通过的结果，未将这些记录改写成成功。
Neutrino 使用原版 `background run`，单核和四核启动分别约 84 秒和 38 秒；本机同时运行其他
QEMU，这些耗时仅是本轮观察值。

验收运行来自隔离的 `codex/node24-typescript` 分支；源文件和最小集成补丁已增量同步到主工作区，
没有将并行工作区的其他改动带入验收结论。内核修复的本地 OpenXJ380 提交为 `72065fe91402`。
格式整理前单核内核 SHA-256 为
`b25df233e03335469bf12e75a2b140d9eedcf9b45deba5900282299e0f0edf63`；
最终四核和交付镜像内核为
`397511d7297941f50ba8450fc298e4f63b2b724e956ccc048bb7b0e2559b05b9`。
两者全部 ELF `PT_LOAD` 段的地址、长度、标记和内容逐字节一致，仅调试信息不同；比较结果在
`out/typescript24/kernel-format-equivalence.json`。

干净镜像为 `out/XJ380-node24-typescript.img`（ext4，1100 MiB），SHA-256：
`e3e4e7d47db02f80ef0504829b9801ee25795e79eec09277d3904c5ff06876fc`。
它包含原版 Node/npm 和 `/apps/nodejs24/typescript/project` 源码，首次启动走正常账号创建流程，
没有验收账号、预装项目依赖或编译缓存。镜像元数据在 `out/typescript24/release.json`。


## 官方 neutrino web 分离启动器

本阶段继续使用原版 Node.js 24.22.3、npm 11.19.1 和 `@xingjisoft/neutrino` 0.7.0，
目标是实际运行 `neutrino web`，由它创建分离的服务进程。`npm run neutrino:web` 也调用同一
上游入口。下列命令在已完成 `npm ci` 的项目中择一执行；每次使用独立的配置目录：

```sh
PATH="$PWD/node_modules/.bin:$PATH" NEUTRINO_HOME="$HOME/neutrino-web-direct" \
    neutrino web --no-tray --port 8765 --host 0.0.0.0
NEUTRINO_HOME="$HOME/neutrino-web-npm" \
    npm run neutrino:web -- --port 8765 --host 0.0.0.0
```

根据实际 QEMU 故障，修复了三个内核路径：

- ext4 普通文件读取使用已有的连续块验证和最多 32 块合并读取，减少 ELF、共享库加载时的
  单块设备命令。空洞、未写入 extent 和不连续映射仍由原生读取器验证；目录和符号链接保持
  单块读取，没有引入预读缓存或第三方文件系统代码。
- 阻塞 `wait4` 在没有退出消息时使用 1 ms 的调度睡眠，让单核上的 Node 子进程获得 CPU。
  等待前不保留子进程或 IPC 指针，醒来重新执行原有的生命周期固定和领取协议；WNOHANG
  仍立即返回。IRQ 作用域允许等待时抢占，并在返回前恢复入口状态；待处理信号返回 EINTR。
- 内核接管的 Linux 子进程可能在接管之后才退出为 ZOMBIE。永久内核父进程的回收器现在
  可以领取这些子进程，仍检查操作引用、CPU 引用、wait 所有者和 FD 清理状态。普通父进程
  的僵尸子进程继续留给 waitpid。

上游 `dist/background.js` 的 `START_TIMEOUT_MS = 12_000` 保持原样。该窗口从同步 spawn
返回后开始计算，不等于外部观察的整个 CLI 启动耗时；验收要求原始启动器自己报告服务已就绪，
没有在超时后切换到直接服务命令。

专用验收器复用先前真实客体 `npm ci` 安装的固定项目，而不重复冷安装。启动前后逐一比较
89 个 SRI 固定 tarball 的 1488 个原始文件，其中 Neutrino 为 236 个文件；锁文件、上游脚本
和启动窗口均不得改变。每种 CPU 配置使用一次开机，先直接运行官方入口，再运行 npm 包装。
每次创建全新的 Neutrino 配置目录，完成 10 个 HTTP 请求，包括首页及静态资源、未授权拒绝、
错误密码、正常登录、配置读写、鉴权 ping 和正常关闭。随后确认观察到的 owner、服务、npm、
脚本 shell 和更新查询子进程均从 procfs 消失，控制器与父 shell 的 FD 集合恢复。

Neutrino 的原始版本检查会启动 `npm view`。需要代理的环境沿用前文的 HTTP CONNECT 配置；
本轮使用可达的代理，并通过普通 npm 配置设置 `fetch_retries=0`、`fetch_timeout=30000`，
避免外部 registry 不可达时更新查询继续存活数分钟。没有设置 TLS 校验豁免或修改查询代码。
这些是运行环境设置，不作为没有代理时外网可达性的证据。

```sh
python3 tests/run_neutrino_qemu.py --artifact-dir /tmp/neutrino-web-1cpu \
    --installed-project /path/to/previous-guest/typescript-project \
    --npm-cache /path/to/previous-guest/typescript-cache \
    --cpus 1 --timeout 900 --gui-regression --proxy-url http://10.0.2.2:7890
python3 tests/run_neutrino_qemu.py --artifact-dir /tmp/neutrino-web-4cpu \
    --installed-project /path/to/previous-guest/typescript-project \
    --npm-cache /path/to/previous-guest/typescript-cache \
    --cpus 4 --timeout 900 --gui-regression --proxy-url http://10.0.2.2:7890
```

同次开机还复验默认参数的 Node 脚本、实际完成的 TurboFan 优化、9 次基础 Node HTTP 请求，
以及 HTTP 活动期间第二终端和控制中心的绘制与输入。QEMU 使用 TCG、`-cpu max`、2 GiB
内存和 AHCI 磁盘；单核与四核只改变 CPU 数量。原始失败日志和汇总器修正前的报告保留在
验收归档的 `history/`，没有将失败报告改写成成功。

2026-11-17 的最终验收使用合并后的 XSK2.1 / GuoqiFish 基线，包含共享的 futex 受保护
等待取消修复。结果如下：

| 检查 | 单核 | 四核 |
|---|---|---|
| 原始 `neutrino web` / `npm run neutrino:web` | 通过 / 通过 | 通过 / 通过 |
| Neutrino HTTP、鉴权、配置读写、正常关闭 | 20 次通过 | 20 次通过 |
| 观察到的全部后代回收、控制器与 shell FD 恢复 | 通过 | 通过 |
| 默认 JIT、实际完成的 TurboFan 优化记录 | 通过 | 通过 |
| 原有 Node HTTP 与第二终端、控制中心输入绘制 | 9 次通过 | 9 次通过 |

外部观察的直接入口 / npm 入口总启动耗时分别为 14.537 / 19.917 秒和 10.134 / 14.629 秒；
这些包括 Node、CLI 和同步 spawn 的耗时，不是上游 12 秒服务等待窗口的测量，也不作为
性能保证。原始包的等待窗口未修改，两种入口均自行报告成功。

75 项专项回归全部通过；纳入共享 futex 修复后，额外运行的 10 项等待、回收、IRQ、ABI、
时钟与验收器联合回归也全部通过。两组使用相同内核，SHA-256 为
`910c2e597ef4887f8240e9cd8129756e6aa7e70df540d4af70c0a9dd17297e78`。
内核修复提交为 `80265132105b`。汇总在 `out/neutrino24/acceptance.json`，
原始完整结果在 `out/neutrino24/qemu-1cpu/result.json` 和
`out/neutrino24/qemu-4cpu/result.json`；相邻目录保存 QEMU 命令、HTTP 响应、客体报告、
串口和截图。`evidence-sha256.json` 为归档文件摘要；大镜像和依赖树留在报告标注的原始目录，
此归档不是新的干净发布镜像。

本阶段的范围是官方 Web 启动器、鉴权服务与退出回收。交互式 TUI、模型推理、托盘集成、
原生扩展和长期压力负载仍需各自验收。
