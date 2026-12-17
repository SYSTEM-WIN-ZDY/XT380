# 应用多语言适配：并行会话分工

本阶段只迁移代码、提取现有文案、编译和链接。新增译文留到最后；功能测试、运行应用、
QEMU、截图、语言切换和回归验收统一由发起任务的主会话负责。

先阅读根目录及修改路径下适用的 `AGENTS.md`，再阅读 `docs/I18N.md` 和本文。

## 当前基线与文件所有权

这些分工按共享工作目录 `/mnt/c/XJ380/XJ380` 设计。当前框架包含尚未提交的修改和新文件，
也涉及 OpenXJ380、浏览器子模块；不要只基于旧 HEAD 开工。若要改用独立 Git worktree，
先由主会话带入完整基线。共享目录内各会话保持当前分支，不执行 checkout、reset、clean、
整库暂存或整库提交，不回滚其他会话的工作。

每组只修改自己的应用、应用私有头文件、对应现有测试的必要编译适配，以及自己的资源
片段和交付报告。发现未分配的文件或共享接口缺口，记录给主会话，继续完成可独立部分。
不要通过复制系统 ABI 结构、改编译安全选项或重写公共运行时绕过问题。

以下共享区域由主会话维护，各适配组只读：

- `tools/gen_ninja.py`、`tools/gen_i18n.py`、`tools/ninja_build.py`、镜像暂存和 CI 脚本。
- `user/xapi/**`、`user/include/**`、`user/rust_i18n.rs`、`user/rust_text.rs`。
- 共享语言定义、翻译查找、XPaint ABI、原生下拉控件和原子绘制基础设施。
- `translations/zh_CN.json`、`en_US.json`、`zh_MS.json`、`zh_TW.json`、`ja_JP.json`、`fr.json`、`de.json`。
- `docs/I18N.md`、本文及其他组的交付报告。
- `OpenXJ380/**`、第三方实现；G08 对 StardustUI 指定示例的应用层适配是明确例外。

G07 可以修改分配给它的原生 UI 文案，但不改变鼠标路由、下拉控件、锁、调度、权限策略、
安装协议、磁盘操作或安全边界。修改原生 UI 前阅读 `OpenXJ380/docs/SCHEDULER_AND_LOCKING.md`。

## 文案迁移规则

1. 使用稳定、含上下文的 key，迁移实际显示路径；不要只更换双语函数名，或依赖英文原文别名。
2. 每个应用使用自己的命名空间和片段，例如 `fmanager.*` 与
   `translations/zh_CN/fmanager.json`、`en_US/fmanager.json`、`zh_MS/fmanager.json`。
   已存在的公共 key 可以引用，新公共 key 由主会话统一处理。
   xPhoton 与 xMuon 是独立仓库：分别使用 `user/xphoton/translations/<locale>.json` 与
   `user/browser/translations/<locale>.json`，不在父仓库重复存放。
3. 原有中英文逐字提取，不在这一阶段润色或新增翻译。只有一种原文时，两个基础语言
   先保留相同原文，并在报告列出待补译 key；保证 zh_CN/en_US 标识集合相同。
4. 新建 zh_MS 条目复制对应中文；保留已有 zh_MS 自定义内容。其他四种新增语言暂不填译文，
   不用空字符串充当缺项，不放“待翻译”等用户可见占位文字。
5. 覆盖标题、菜单、工具栏、提示、状态、错误、确认窗口、帮助和必要的日期/星期/月份入口。
   迁移只决定显示内容，不改原有业务行为；保留现有中英文字段含义、格式参数和换行。
6. 用户文件、网页正文、文件名、路径、命令/参数、协议字段、注册 ID、测试标记和机器输出
   保持原义。剩余硬编码必须分类说明，不能仅凭是否含中文决定替换。
7. 七个持久化 ID 固定为 0=zh_CN、1=en_US、2=zh_MS、3=zh_TW、4=ja_JP、5=fr、6=de。
   显示层不能再把其他 ID 归一化成 0/1。读取用户偏好和回退使用现有框架。
8. 保留原有刷新规则；普通应用至少重新打开后采用当前语言。布局使用已有文字测量、
   换行和裁剪设施，注意格式化字符串和 UTF-8，保留命中区域与绘制位置的一致性。

## 并行编辑与串行编译

源码可以按所有权并行编辑。共享 `out/`、生成目录和 Ninja 日志只能有一个编译写入者。

所有组使用同一把文件锁 `/tmp/xj380-i18n-build.lock`。先在组专用临时目录准备好完整的
中/英/MS 片段，再在**同一个持锁进程**中依次完成：

1. 发布本组已经配齐 key 的三语言片段，避免生成器读到只更新了一种语言的中间状态。
2. 通过项目 `./ninja -f build.ninja i18n` 先生成目录。
3. 通过项目 `./ninja -f build.ninja <本组目标> -j4` 编译、链接本组应用。

可用 `flock` 或 Python `fcntl.flock` 持有上述锁；锁必须覆盖资源发布到编译结束，不能只
保护其中一个步骤。退出进程自动释放锁，不删除锁文件。临时产物和日志使用
`/tmp/xj380-i18n-Gxx-*`。只改 `--out` 清单路径不会隔离 Ninja 的全部输出。

根 `.dontclean` 优先于上述协作锁：出现时按 AGENTS.md 停止新操作，不删除、不绕过。
遇到预检明确提示构建图已刷新，按提示重跑；其他失败应修复或如实报告。

本阶段不执行应用、宿主行为测试、QEMU、截图、镜像制作或安装流程；可以进行生成器的
静态资源校验、语法检查和编译/链接。不要把编译成功写成“功能测试通过”。
`--strict` 完整七语言检查留到翻译阶段，当前缺译不应通过伪造译文补齐。

新引入 `<user/i18n.h>` 的原生编译单元，需要显式依赖生成目录；分组报告其路径，
主会话统一修改生成器并验证干净构建。无现有 Ninja 目标的遗留源码可使用现有目标的
实际编译/链接参数在组专用临时目录检查，不擅自新增发布应用或改镜像布局。

## G01：桌面、账户入口与控制中心

所有权：`user/init.cpp`、`user/login/**`、`user/desktop/**`、`user/dock/**`、
`user/ctrlmenu/**`、`user/launcher/**`、`resources/ctrlmenu.settings`。

资源前缀/片段：`init`、`login`、`desktop`、`dock`、`ctrlmenu`、`launcher`。

覆盖登录、首次建户、账户弹窗、桌面菜单和小组件、Dock、控制中心全部配置页/动态文案、
应用陈列与启动器。配置文本迁移为 `tr:key`，保留 `@动态值` 和 action。
保留已经完成的七语言下拉框及其取消、保存语义。启动器同时检查当前语言的显示和搜索，
保留既有搜索别名。Rust 只改 launcher 自身，不改公共 Rust 运行时。

编译目标：`out/init.elf out/login.elf out/desktop.elf out/dock.elf out/ctrlmenu.elf out/launcher.elf`。

报告：`docs/i18n-adaptation-status/g01-desktop.md`。

## G02：文件与归档工具

所有权：`user/fmanager/**`、`user/filedlg/**`、`user/xarchive/**`、`user/elfrun/**`、
`user/xmlviewer.cpp`。

资源前缀/片段：`fmanager`、`filedlg`、`xarchive`、`elfrun`、`xmlviewer`。

覆盖列表/侧栏/上下文菜单、打开保存对话框、归档 GUI/CLI、运行程序及 XML 查看器的用户界面。
保留文件名、扩展名、路径、归档内容及命令语法；不要翻译数据本身。处理现有状态字符串
缓存和参数化错误，避免使用临时字符串指针。XArchive 必须保留 `-mgeneral-regs-only` 等选项。

编译目标：`out/fmanager.elf out/filedlg.elf out/xarchive.elf out/elfrun.elf`。
XML Viewer 当前无独立目标，按前述规则进行独立临时编译/链接并报告，不改共享生成器。

报告：`docs/i18n-adaptation-status/g02-files.md`。

## G03：日常工具与输入法界面

所有权：`user/calc/**`、`user/taskmgr/**`、`user/calendar/**`、`user/alarmclock/**`、
`user/xjver/**`、`user/texter/**`，以及 `user/inmeth_pinyin/settings.cpp`、`main.cpp` 的界面部分。

资源前缀/片段：`calc`、`taskmgr`、`calendar`、`alarmclock`、`xjver`、`texter`、`pinyin_settings`、`pinyin_ui`。

覆盖 Rust 和 C++ 界面；为日期、星期、月份、重复计划、计时单位保留可本地化资源入口，
保持现有中英显示。不要仅把日期显示继续分成“英文/其余中文”。共享格式能力不足时报告
给主会话。输入法仅迁移界面和设置文案，不改引擎、词库、候选词、学习模型或生成文件。

编译目标：`out/calc.elf out/taskmgr.elf out/calendar.elf out/alarmclock.elf out/xjver.elf
out/texter.elf out/inmeth_pinyin.elf out/pinyin_settings.elf`。

报告：`docs/i18n-adaptation-status/g03-utilities.md`。

## G04：图像、多媒体与截图

所有权：`user/xphoton/**`、`user/gallery/**`、`user/picturer/**`、`user/snippingtool/**`、
`user/audio_demo.cpp`、`user/mp3_decode.cpp`。

资源前缀/片段：`xphoton`、`gallery`、`picturer`、`snippingtool`、`audio_demo`、`mp3_decode`。
必要的图像工具共享文字可使用本组独占的 `image_tools.*` / `image_tools.json`。

xPhoton 与 Gallery 共用的第一方源码由本组统一处理，避免重复定义和冲突。
覆盖工具菜单、画布/图像对话框、相册操作、查看器、截图提示以及音频界面/帮助。
不修改编解码器、第三方实现、绘制底层、音频驱动、图像/音频数据或测试协议输出。

编译目标：`out/xphoton.elf out/gallery.elf out/picturer.elf out/snippingtool.elf
out/audio-demo.elf out/mp3-decode.elf`。

报告：`docs/i18n-adaptation-status/g04-media.md`。

## G05：终端、Shell、网络工具

所有权：`user/shell/**`、`user/busyterm.rs`、`user/chat.cpp`、`user/netcfg.cpp`、
`user/httpget.cpp`、`user/nut/**`、`user/bcms-sp.cpp`。

资源前缀/片段：`shell`、`busyterm`、`chat`、`netcfg`、`httpget`、`nut`、`bcms_sp`。

覆盖窗口菜单、帮助、交互提示、连接/下载状态和面向用户的错误。
命令名、选项、脚本语义、ANSI/终端控制序列、管道/IPC/HTTP 协议及远端返回正文保持原义。
`user/https_client.cpp`、`user/http_tls_compat.cpp`、公共网络运行时及第三方库只读；
共享错误映射需求交主会话。Rust 只改 busyterm，不改公共 Rust 运行时。

编译目标：`out/shell.elf out/busyterm.elf out/chat.elf out/netcfg.elf out/httpget.elf
out/nut.elf out/bcms-sp.elf`。

报告：`docs/i18n-adaptation-status/g05-terminal-network.md`。

## G06：浏览器

所有权：`user/browser/**` 中第一方浏览器界面、错误消息、表单缺省文案与语言声明。
`user/browser/third_party/**` 以及启动/ABI/TLS/分配器实现不在改造范围。

资源前缀/片段：`browser`，使用 `browser.*` key 细分 UI、错误、表单等上下文。

迁移独立的 browser_tr、bool english 错误分支、内部错误页及其他用户可见硬编码。
梳理 navigator.language/languages、内部页面 lang 的映射，保持 zh_MS 的内部身份，
对外语言标记的映射明确记录。不要翻译网站正文、URL、用户输入或改变网络/TLS行为。
浏览器是子模块，保留已有修改，报告子模块内的实际文件；不自行切分支或提交。

编译目标：`out/browser.elf`。使用现有 hosted C++/TLS 链接规则，不绕过其自定义启动入口。

报告：`docs/i18n-adaptation-status/g06-browser.md`。

## G07：安装器与原生系统界面

所有权：`user/installer/**`、`special/xinstaller.cpp`、`graphics/permissions.cpp`、
`graphics/toast.cpp`、`graphics/highlight.cpp`、`graphics/desktop.cpp`，以及
`driver/ps2/mouse.cpp`、`graphics/window/windowm.cpp` 的用户可见菜单/默认文字。
还包括父项目的 `kernel/highlight_notice.cpp`、`kernel/settings_change_notice.cpp`、
`kernel/screen_capture_notice.cpp` 中的用户通知文案。

资源前缀/片段：`installer`、`native_installer`、`permissions`、`system_ui`、`system_notices`。

覆盖安装器页面/进度/错误、权限授权、通知、原生窗口及任务栏菜单。
适用处使用既有下拉控件，但安装器显示语言与安装包目标系统语言必须分开；
不放开当前安装器不支持的目标语言修改、分区或安装模式，不改变确认和权限含义。
产品原生层使用 `xj380_translate`，不要让 OpenXJ380 核心依赖父项目翻译目录。
保留本轮下拉输入路由及原有锁边界，不为取语言在自旋锁内读文件或解析 JSON。

编译目标：`out/installer.elf out/graphics.sys out/kernel.krl`。
报告所有新包含生成目录的原生编译单元，显式依赖由主会话统一补齐。

报告：`docs/i18n-adaptation-status/g07-native-installer.md`。

## G08：示例、兼容程序与覆盖补漏

所有权：`user/sigtest.cpp`、`posixdemo.cpp`、`libctest.cpp`、`fbtest.cpp`、`msgtest.cpp`、
`animation_demo.cpp`、`highlight_demo.cpp`、`ccompat_demo.c`、`dyn_hello.c`、`cp537.cpp`、
`user/permission-demo/**`、`user/rtld_demo/**`、`user/xapi_demo/**`；以及
`frameworks/StardustUI/examples/helloworld/**`、`layout/**`、`duckchat/**` 的应用层源码。

资源前缀/片段：对应示例名，使用下划线形式，例如 `animation_demo`、`permission_demo`；
StardustUI 示例使用 `stardust_helloworld`、`stardust_layout`、`stardust_duckchat`。

只迁移面向人的窗口、菜单、操作提示和帮助。断言、测试标记、探针/动态链接器协议及
有意验证固定字符串的返回值保持原样，并逐项报告豁免原因。
StardustUI 只做指定示例或应用平台边界适配，保持其他平台构建，不改通用框架/渲染器。
确有 SDK/include 兼容或构建依赖缺口时交主会话，不复制系统 ABI 或私自修改共享生成器。

核对 `tools/gen_ninja.py`、`tools/ninja_build.py` 的应用和暂存清单；对于 OpenXJ380 提供的
原生/EPF 动态示例只做用户界面/测试协议分类审计，不修改提供者源码或为其引入父项目依赖。
发现不在任何组的应用，报告主会话，不抢改其他组文件。

编译现有对应目标，包括 `out/sigtest.elf out/posixdemo.elf out/libctest.elf out/fbtest.elf
out/msgtest.elf out/animation-demo.elf out/highlight-demo.elf out/ccompat-demo.elf
out/dyn-hello out/cp537.elf out/permission-demo.elf out/rtld-demo.elf out/xapi-demo.elf
out/helloworld.elf out/layout.elf out/duckchat.elf`；不存在的可选目标按实际清单报告，不杜撰通过。

报告：`docs/i18n-adaptation-status/g08-examples.md`。

## 每组交付报告

报告至少包括：

- 状态：编译通过 / 编译未通过 / 等待共享能力；明确“未执行功能测试，待主会话统一验收”。
- 本组应用、实际修改文件和资源片段，子模块修改单独列明。
- 各应用 key 数量，zh_CN/en_US 一致性、zh_MS 处理、单一原文的待补译 key。
- 剩余硬编码及其分类，不能遗漏后直接声称全部适配。
- 实际编译/链接命令、退出结果、日志绝对路径；未覆盖的目标和原因。
- 需要主会话处理的共享接口、构建依赖、资源格式或其他跨组问题。

主会话在各组完成后统一处理共享需求、干净构建和覆盖补漏，再执行宿主行为测试、
临时镜像 QEMU、七语言选择/回退、登录、正常应用启动、布局和权限/安装器回归。
新增翻译仍留到此轮代码适配与验收之后。
