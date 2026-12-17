# G08 示例、兼容程序与覆盖补漏

状态：部分适配，等待共享能力；构建结果见下文。**未执行功能测试，待主会话统一验收**。未运行示例、宿主行为测试、QEMU 或镜像制作。

## 已修改及资源

- `user/animation_demo.cpp`：窗口标题、动画说明、交互提示；4 个 `animation_demo.*` key。
- `user/msgtest.cpp`：实际通知标题、正文和动作；26 个 `msgtest.*` key；串口日志及通知的测试名称、ID、键、路径保持原样。
- `user/highlight_demo.cpp`：交互窗口、状态及 A–E 默认通知；10 个 `highlight_demo.*` key。`--sequence` 固定通知保持原样，供次序和中断探针使用。
- `user/cp537.cpp`：标题和按钮；2 个 `cp537.*` key。绘制的原始聊天片段、姓名、时间和文字编码样本视为演示数据保留。
- 资源为 `translations/{zh_CN,en_US,zh_MS}/{animation_demo,msgtest,highlight_demo,cp537}.json`。中英文各 42 个同名 key，`zh_MS` 逐项复制中文。所有 42 个 key 都只有一种现有原文；另一基础语言先保留相同原文，全部待最终翻译。其他四种语言未新增内容。
- StardustUI 子模块：本组尚未修改；见下列缺口。

- `animation_demo` 待补译：`animation_demo.linear`、`animation_demo.ease_out`、`animation_demo.instructions`、`animation_demo.title`。
- `msgtest` 待补译：`msgtest.nondesktop_title`、`msgtest.nondesktop_text`、`msgtest.compat_title`、`msgtest.compat_text`、`msgtest.overflow_first_title`、`msgtest.overflow_first_text`、`msgtest.overflow_second_title`、`msgtest.overflow_second_text`、`msgtest.overflow_third_title`、`msgtest.overflow_third_text`、`msgtest.overflow_fourth_title`、`msgtest.overflow_fourth_text`、`msgtest.key_initial_title`、`msgtest.key_initial_text`、`msgtest.key_updated_title`、`msgtest.key_updated_text`、`msgtest.path_icon_title`、`msgtest.path_icon_text`、`msgtest.bad_icon_title`、`msgtest.bad_icon_text`、`msgtest.action_title`、`msgtest.action_text`、`msgtest.action_a`、`msgtest.action_b`、`msgtest.close_title`、`msgtest.close_text`。
- `highlight_demo` 待补译：`highlight_demo.message_0`、`highlight_demo.message_1`、`highlight_demo.message_2`、`highlight_demo.message_3`、`highlight_demo.message_4`、`highlight_demo.title`、`highlight_demo.instructions`、`highlight_demo.ordinary`、`highlight_demo.restricted`、`highlight_demo.status`。
- `cp537` 待补译：`cp537.title`、`cp537.button`。

## 未完成的界面和共享缺口

- `permission-demo`：标题、24 个操作按钮、权限说明、文件选择提示和选中状态仍硬编码。它明确要求初次启动不加载 locale/settings/icons，以保持 Visitor 权限基线；现有 `xj380_read_language()` 访问用户设置并解析 JSON。请求主会话提供不会影响此基线的语言取得方式，再迁移可见文字。其屏幕历史同时写入串口和导出报告，不能直接翻译而改变探针协议；需分离显示文字与机器记录。
- StardustUI `helloworld`（窗口、标签、按钮、滚动状态、文本框示例）、`layout`（窗口标题）、`duckchat`（连接界面、状态和系统消息）仍硬编码。现有 StardustUI 编译使用 `-nostdinc` 且没有产品 `user/include`、`user/xapi/include` 和 `include` 路径；现有 `xj380_read_language` 及其依赖无法直接在该编译边界使用。请求主会话提供 SDK/include 与 Ninja 依赖方案；非 XJ380 平台须保留原文及构建能力。没有通过复制 ABI 或修改公共生成器绕过。
- `ccompat_demo.c` 的 C 控制台标题、用户/tick 信息和退出提示未迁移：现有语言读取辅助函数是 C++ 头文件，需要共享 C 接口或经主会话认可的 C 应用边界。`rtld_demo/main.c` 的 `Usage: /user/rtld-demo.elf [result-file]` 是面向人的帮助，但该目标是独立动态链接器探针，不能引入父项目运行时；需要单独决定帮助文案接口。
- 上述未迁移界面属于待处理项，不是豁免；布局及七语言切换尚待统一验收。

## 保留的硬编码与逐项豁免

- `sigtest.cpp`：所有串口步骤、返回码、通过/失败标记是信号探针输出，保留。
- `posixdemo.cpp`：开始、通过、失败和完成消息是 POSIX 测试标记；`/posixdemo.tmp`、测试载荷、`writev` 内容用于文件/系统调用验证，保留。
- `libctest.cpp`：测试名称、通过/失败和开始/结束输出为测试标记；字符串、格式串、预期结果、环境变量名与 `perror` 样本用于 libc 固定字符串验证，保留。
- `fbtest.cpp`：设备路径、open/ioctl/mmap/pan 失败及通过输出为帧缓冲探针协议，保留。
- `msgtest.cpp`：串口回调、开始/完成、返回值日志、`nondesktop`/`overflow-*`/`key-*` 等测试名、参数 `--expect-nondesktop`、数字 key/action ID 和图标路径为探针或协议，保留；可见 toast 内容已提取。
- `animation_demo.cpp`：`--smoke`、`ANIMATION_SMOKE` 输出、失败原因、时间和数值是测试协议，保留。
- `highlight_demo.cpp`：`highlight-demo: style=... result=...` 串口记录、`--sequence` 和其固定七条通知属于顺序/抢占探针；用户指定通知内容按原样传递。
- `cp537.cpp`：`114514` 串口标记、`cp357` 零长度写入、`/shell.elf` 路径，以及带人名和时间的绘制内容为原始数据/兼容示例，保留；注释中的 HariMain 旧版不是运行路径。
- `dyn_hello.c`：宿主动态加载器示例的 `[dyn-hello]`、auxv、sysconf 和 write 探针输出保持原样；该目标不链接 XAPI。
- `rtld_demo`：`RTLD_USER_DEMO`、`[PASS]`、失败原因、地址、符号、构造/析构输出和结果文件是动态链接器探针协议；命令路径和参数原样保留。独立的人类 Usage 文案列为未完成。
- `xapi_demo`：`XAPI_DEMO`、`[PASS]`、断言标签、环境变量、退出参数、文件往返载荷和待比较字符串属于测试协议或固定验证值，保留。
- `permission-demo`：`PERMISSION_DEMO` 串口/报告记录、PASS/FAIL、权限位、操作名称、进程模式、路径、探针文件载荷和返回值为协议或测试数据，保持原样；屏幕专用文字未完成，见上文。
- StardustUI：调试日志、DuckChat 配置 JSON 键、路径、主题名、用户名默认值、网络消息和用户输入是日志、协议或数据；其中可见的应用标签及系统消息仍需迁移。
- OpenXJ380 提供的 native/EPF 动态示例及 TLS/C++ TLS 示例：`RTLD_DEMO`、`EPF_DYNAMIC`、`TLS_TRACE`、`*_TLS PASS/FINI` 等是动态加载、重定位、线程和析构探针输出，文件参数与测试数据属协议；未见独立图形界面。只审计，未改提供者源码或引入产品依赖。

## 构建与镜像清单审计

`tools/gen_ninja.py` 所列常规应用均可对应 G01–G08；`user/https_client.cpp`、`http_tls_compat.cpp` 是共享网络支持源码，不是独立应用。`user/xmlviewer.cpp` 已分配 G02，但无独立目标。未发现额外未分组的常规应用；OpenXJ380 native/EPF 测试按上述只读审计处理。

`tools/ninja_build.py` 的常规镜像暂存未见 `init.elf`、`chat.elf`、`httpget.elf`、`fbtest.elf`、`ccompat-demo.elf`、`cp537.elf` 的复制项；其中 `httpget.elf` 在安装器产物依赖列表中但仍未见复制。是否有意不发布需主会话核实，不能仅据此认定缺陷。`rtld-demo`/`xapi-demo` 暂存到 `/user`；三个 StardustUI 示例仅在产物存在时复制。未更改暂存清单。

## 编译/链接

在同一持锁进程中发布三语言资源，依次执行以下命令；退出时释放 `/tmp/xj380-i18n-build.lock`：

- 首次 `./ninja -f build.ninja i18n` 退出 1，预检提示已刷新构建图；日志 `/tmp/xj380-i18n-G08-work/i18n-preflight.log`。按提示重新取得锁后重试。
- 重试 `./ninja -f build.ninja i18n` 退出 0；日志 `/tmp/xj380-i18n-G08-work/i18n.log`。
- `./ninja -f build.ninja out/sigtest.elf out/posixdemo.elf out/libctest.elf out/fbtest.elf out/msgtest.elf out/animation-demo.elf out/highlight-demo.elf out/ccompat-demo.elf out/dyn-hello out/cp537.elf out/permission-demo.elf out/rtld-demo.elf out/xapi-demo.elf out/helloworld.elf out/layout.elf out/duckchat.elf -j4` 退出 0；日志 `/tmp/xj380-i18n-G08-work/build.log`。日志显示更新了四个修改单元及相关链接；`dyn-hello`、`rtld-demo` 和 `xapi-demo` 等没有构建动作的目标由 Ninja 判定为最新，并非本次重新编译。
- 静态核对四组片段：中英文 key 集合一致，`zh_MS` 内容与中文一致；`git diff --check` 对四个修改源码退出 0。

现有清单中的 16 个目标均已请求且构建命令成功，无缺失目标；但上述未迁移的界面仍需共享能力，目标编译成功不代表其适配完成。

## 主会话整合更新

主会话已通过 `xapi_GetLanguage()` 补齐权限演示的无文件访问界面适配，分离可见历史与原始串口/导出记录；C 演示使用 C 接口，RTLD Usage 使用纯 C 目录查找，三个 StardustUI 示例在产品边界接入翻译。原有测试协议保持原样，详见 integration.md。
