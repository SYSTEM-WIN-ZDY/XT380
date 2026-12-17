# 输入法系统与 XAPI 扩展

## 使用与构建

首次登录后，系统将镜像中的 `/apps/xingji-pinyin/inmeth_pinyin.elf` 注册为
`xingji.pinyin` 并启用。输入法程序源代码位于 `user/inmeth_pinyin/`。
“设置 → 语言 → 输入法”可以轮换已安装项或启用直接输入。

拼音输入使用小写字母，`v` 表示 ü，单引号分隔音节。
空格选择首项，数字 1–9 或鼠标点击选择对应项；`-` / `=`、PageUp / PageDown
翻页，横向候选末尾的 `<` / `>` 也可用鼠标翻页；Backspace 编辑，Esc 取消，Enter 提交拼音原文。
单独按下并松开左/右 Shift 切换中英文，Shift 与字母、方向键或 Ctrl/Alt/Win
组合时不切换。切换成功后，在文本光标附近显示约 0.9 秒的“中”/“ABC”气泡；
移动焦点会取消提示，气泡不会捕获鼠标点击。气泡为高 24 px、圆角半径 12 px 的纯白胶囊，黑字，无阴影及尖角。英文模式的普通按键由内核直接投递应用。
Caps Lock 和大写字母直接输入。
有未完成拼音时切换英文或输入大写，将先提交拼音原文。

中文模式自动转换逗号、句号、问号、叹号、分号、冒号、括号、书名号、顿号、
引号，以及 `^`/`_` 对应的省略号/破折号。引号交替开闭；拼音串中的单引号
仍用于分隔音节（如 `xi'an`）。输入标点先确认当前完整候选，再提交中文标点，
没有完整转换时保留拼音原文。英文模式、Caps Lock 和 Ctrl/Alt/Win 快捷键不转换标点。

```sh
python3 tools/gen_ninja.py --out build.ninja
ninja -f build.ninja all
ninja -f build.ninja vdisk
python3 -m unittest discover -s tests -p 'test_input_method.py' -v
python3 -m unittest discover -s tests -p 'test_ime_user_store.py' -v
python3 -m unittest discover -s tests -p 'test_recoverable_mutex.py' -v
```

`ninja all` 生成 `out/inmeth_pinyin.elf` 和 `out/pinyin_settings.elf`。
两个 ELF 属于同一个应用，统一安装到 `/apps/xingji-pinyin/inmeth_pinyin.elf` 和
`/apps/xingji-pinyin/settings.elf`。直接运行后者打开设置；普通启动前者也会打开设置。
控制中心只保留切换已安装输入法和直接输入，输入法偏好由独立设置程序管理。
首次读取旧注册信息时，产品层迁移星际拼音曾在 `/apps/system` 下的路径和
`/apps/xingji-pinyin/inmeth_pinyin/inmeth_pinyin.elf`，保留其他注册信息、当前选择和模式。
旧拆分目录中的文件关联也会迁移到共享目录；已使用当前路径的配置保持不变。
镜像构建负责安装程序及词库许可证。
词库构建完全离线，原始数据和许可证在 `user/inmeth_pinyin/data/`，
来源提交与 SHA-256 记录在 `SOURCES.json`，生成时验证校验和：

| 数据 | 来源 | 用途 |
| --- | --- | --- |
| `pinyin.txt` | [pinyin-data v0.15.0](https://github.com/mozillazg/pinyin-data/tree/v0.15.0)（MIT） | 单字及多音字兜底 |
| `phrases.txt` | [phrase-pinyin-data](https://github.com/mozillazg/phrase-pinyin-data/tree/cee0ed6e6e4898580cafd2bd5e3723e20b214aa0)（MIT） | 词语的实际读音 |
| `frequency.txt` | [jieba](https://github.com/fxsjy/jieba/tree/67fa2e36e72f69d9134b8a1037b83fbb070b9775)（MIT） | 常用字词频率 |
| `platform_words.tsv` | 本项目 | 平台用语与保留的常用短语先验；不冒充语料统计 |

Ninja 自动运行 `generate_lexicon.py`，生成忽略目录
`out/inmeth_pinyin/lexicon.generated.h` 及 `.stats.json`。
当前索引有 389,222 个字词、397,870 个读音项、20,419 条词间转移。
只读索引约 14 MiB，输入法 ELF 约 17 MiB；运行时解码状态与用户模型另占约 2 MiB。
许可证及来源清单安装到 `/system/licenses/inmeth_pinyin/`。
旧 `generate_dictionary.py` 仅保留用于旧索引，不参与当前输入法构建。

## XAPI 编号

声明位于 `user/xapi/include/xime.h`，包装函数在 `user/xapi/xime.cpp`。
所有调用的第一个参数均为请求结构体指针；结构体需要设置
`size = sizeof(结构体)`；v1 使用 `version = XIME_ABI_VERSION`（值仍为 1），
v2 使用 `version = XIME_ABI_V2`（值为 2），其余字段先清零。
成功返回 0，失败返回负 errno；获取空事件队列返回 `-EAGAIN`。

| 编号 | 宏 | 包装函数 | 结构体 | 调用权限 |
| --- | --- | --- | --- | --- |
| 7474 | `XAPI_IME_REGISTER` | `xapi_ImeRegister` | `XImeRegistration` | 普通程序，仅注册自身 |
| 7475 | `XAPI_IME_ENUM` | `xapi_ImeEnum` | `XImeList` | 普通程序，只读列表 |
| 7476 | `XAPI_IME_GET_STATE` | `xapi_ImeGetState` | `XImeState` | 普通程序，只读状态 |
| 7477 | `XAPI_IME_SET_ACTIVE` | `xapi_ImeSetActive` | `XImeSelect` | 系统启动的设置程序 |
| 7478 | `XAPI_IME_UNREGISTER` | `xapi_ImeUnregister` | `XImeSelect` | 系统启动的设置程序 |
| 7479 | `XAPI_IME_ATTACH` | `xapi_ImeAttach` | `XImeSession` | 系统启动的当前输入法 |
| 7480 | `XAPI_IME_GET_EVENT` | `xapi_ImeGetEvent` | `XImeEvent` | 已绑定的输入法进程 |
| 7481 | `XAPI_IME_REPLY_EVENT` | `xapi_ImeReplyEvent` | `XImeReply` | 已绑定的输入法进程 |
| 7482 | `XAPI_IME_UPDATE_UI` | `xapi_ImeUpdateUi` | `XImeUi` | 已绑定的输入法进程 |
| 7483 | `XAPI_IME_SET_MODE` | `xapi_ImeSetMode` | `XImeMode` | 当前输入法或其专用设置程序 |
| 7484 | `XAPI_IME_SET_CONTEXT` | `xapi_ImeSetContext` | `XImeContext` | 窗口所属进程 |
| 7485 | `XAPI_IME_USER_DATA` | `xapi_ImeUserData` | `XImeUserData`（v2） | 已绑定输入法或专用输入法设置程序，按操作限制 |

本扩展沿用 [XAPI 1.3](https://docs.xingjisoft.com/#/develop/xj380/XJ380_API_Spec_1_3)
的 `MSG_CHAR` UTF-8 语义，未引入 UTF-32 消息或新消息号。
一次 `MSG_CHAR` 的 `lData` 保存一个完整 UTF-8 字符，按内存字节顺序放入低位，
普通原生窗口的 `hData` 为 0。例如“中”的 UTF-8 为 `e4 b8 ad`，`lData = 0xadb8e4`。
多字提交拆成多个完整字符消息；应用不能将 `lData` 截断成 `char`。

Shift 切换复用现有事件和 7483，不新增 XAPI 编号或改变结构体大小。
内核仅在确认单按 Shift 的 `MSG_KEYUP`（value 133）事件上添加
`XIME_MOD_SHIFT_TAP`（32），输入法收到后切换语言；组合键不带该标志。
原始 Shift 按下/松开消息仍成对投递给应用；有拼音待提交时先投递文本再松键。
语言气泡由内核确认模式保存成功后触发，候选面板显示时优先显示候选。

## v2 会话与横向候选

7479–7482 沿用原编号，通过结构体的 size/version 协商版本；没有改变 v1 布局。
新包装函数为 `xapi_ImeAttachV2`、`xapi_ImeGetEventV2`、
`xapi_ImeReplyEventV2`、`xapi_ImeUpdateUiV2`。同一会话必须一直使用协商的版本。

| 结构体 | 字节数 | 新能力 |
| --- | --- | --- |
| `XImeSessionV2` | 24 | `capabilities`、`page_size`；分页与长文本能力位 |
| `XImeEventV2` | 72 | `revision` 绑定用户看到的候选版本 |
| `XImeReplyV2` | 1064 | `text[1024]`，包含结尾 NUL |
| `XImeUiV2` | 4416 | revision、分页 flags、page_size、1024 字节 preedit/preview、9 个 256 字节标签 |
| `XImeUserData` | 96 | 受限用户学习存储请求 |

UI 的 `count` 为当前页条目数，`selected` 为当前页下标，`page` 从 0 开始。
`XIME_UI_PREVIOUS` / `XIME_UI_NEXT` 控制末尾箭头，`XIME_UI_PREDICTION` 标记联想。
`XIME_EVENT_PAGE` 的 value 为 0（上一页）或 1（下一页）；
`XIME_EVENT_LAYOUT` 的 value 为实际可用条目数（1–9）。显示空间足够时每页 9 项。
面板宽度上限 1016 像素，长标签按 UTF-8 边界裁剪，并提供单独预览行；
预览超过屏宽仍会裁剪，提交内容保留完整文本。
鼠标按下和释放必须命中同一项、同一 context/revision，过期点击不提交。
旧 v1 会话继续使用原结构和长度限制。

## 应用接入

内置文本输入框自动获得上下文。自绘编辑器应在焦点、控件或光标位置变化时调用：

```cpp
XImeContext context = {};
context.size = sizeof(context);
context.version = XIME_ABI_VERSION;
context.window = window_handle;
context.control = editor_id;
context.flags = XIME_CONTEXT_ENABLED;
context.caret_x = caret_x;
context.caret_y = caret_y;
xapi_ImeSetContext(&context);
```

坐标相对窗口客户区。切换至非文本控件时将 flags 设为 0；密码字段使用
`XIME_CONTEXT_ENABLED | XIME_CONTEXT_PASSWORD`，其按键不交给输入法。
登录界面禁用输入法。窗口句柄只用于查找内核窗口记录并验证进程归属。
文本编辑器、终端和浏览器地址/查找框已接入；其他自绘控件需要按上述方式接入。
字节型 `xapi_Getch` 逐字节返回 UTF-8，完整字符仍通过 `MSG_CHAR` 提供。

## Linux 图形程序

在新版 QQ 或 Firefox 独立镜像里，点击普通文本框后，可单按 Shift 切换语言，
输入 `nihao` 并按空格选中“你好”。候选栏由星际拼音绘制，选词不改写剪贴板。
Linux 程序需要支持对应的文本输入接口。

- Wayland 服务提供 `zwp_text_input_manager_v3`。编辑器启用文本输入并提交光标矩形后，
  服务以 `commit_string` 和 `done` 发送结果。标记为密码、PIN、隐藏或敏感的字段使用原始按键。
- Xwayland 下，GTK 3 模块 `im-xj380.so` 通过 `_XJ380_IME_V1` 向窗口管理器登记当前编辑器，
  用专属的隐藏窗口接收上屏事件，再发出 GTK 的 `commit` 信号。密码和 PIN 不登记。
  该机制沿用同一用户的 X11 显示会话信任边界。仅使用 Xlib、Qt 自有输入接口或游戏原始键盘的
  程序需要各自的接入方式。
- 只有上述服务的 `XWIN_WAYLAND_INPUT` 窗口会在 `MSG_CHAR` 的 `hData` 收到本次编辑的
  `XImeContext.control`。切换编辑器或失焦会撤销旧标识，过期提交丢弃。输入法放行的
  物理按键仍通过原有 evdev 键码和修饰键传递，应用自行生成字符。

独立镜像在 `/usr/lib/gtk-3.0/3.0.0/immodules.cache` 登记两个 GTK 3 模块。
`linux-gui` 保留用户指定的 `GTK_IM_MODULE` 和 `GTK_IM_MODULE_FILE`。
编译时需要 GTK 3 开发头文件，可用 `pkg-config --cflags gtk+-3.0` 检查。
构建脚本也接受解包到 `out/linux-ime/sdk/usr` 的 x86_64 开发头文件。
模块链接来宾运行库，常规系统镜像不打包这些 Linux 依赖。

用一份新建且从未登录的 QQ 独立盘运行以下离线测试。各次测试只操作临时副本。
两种后端都在真实 GTK 3 文本框中逐字核对中文、英文、密码字段和 Ctrl+A 替换。

```sh
export QQ_IMAGE=out/qq/clean-ime.img
./ninja qq-image -j8
python3 tests/run_linux_ime_qemu.py --backend=x11 --output out/qq/test-ime-x11
python3 tests/run_linux_ime_qemu.py --backend=wayland --output out/qq/test-ime-wayland
```

## 输入法程序接入

程序提交 ID 与显示名称即可注册，注册结构没有路径、默认项或任意 JSON 字段。
内核从当前进程的可执行文件路径生成安装记录。相同信息重复注册成功；
占用其他 ID 或同一程序使用多个 ID 会失败。最多安装 16 项。
注册不会启用输入法，也不授予配置文件或键盘访问权限。
内置拼音支持手动运行注册及 `--register` 注册后退出。

被用户选中后，内核以专用角色启动该程序。程序调用 ATTACH 获得 session，
循环 GET_EVENT；空队列应休眠后重试。RESET 事件用于清除组合状态，无需回复。
每次最多取出一个尚未回复的事件。处理后先 UPDATE_UI，再 REPLY_EVENT。
回复可以透传原消息、消费消息或提交 UTF-8 文本；UI 最多包含 9 个候选。
输入法不持有目标窗口指针，提交目标由内核会话与焦点决定。

每个回复绑定进程、session、context 和 sequence。伪造其他进程身份、过期焦点、
重复回复、未取出的事件、无效 UTF-8 和控制字符提交都会被拒绝。
焦点/控件变化、关闭、exec 会撤销旧上下文。fork/clone 不继承角色或配置访问范围。
输入法异常退出、2 秒未响应或事件队列溢出后，未回复的原消息按顺序回放，
已接受回复保留，旧会话失效；可以在设置中重新选择输入法。

## 连续拼音、整句与学习

小写连续拼音进入音节/词语图搜索，每个位置保留最多 16 条路径。
候选结合词频、词间转移、分词长度和用户选择记录排序，提供整句候选及前缀词候选；
最多保留 256 项。单引号强制音节边界，例如 `xian` 与 `xi'an` 分开处理。
只补全最后一个未输完的音节，不自动补出后续未输入音节。
组合最多保存 255 字节拼音，每条解码路径最多 64 个音节；
超出字节容量的按键不破坏已有组合，无法转换的拼音可继续编辑或按 Enter 提交原文。

选择前缀词会锁定该部分，继续转换剩余拼音；整段完成后一次提交到应用。
Backspace 先编辑剩余拼音，清空后可撤销前一个锁定片段。
整句预测采用有界分词搜索与从词典复合词中提取的回退统计转移，
支持未直接收录整句的组合转换；它是小型统计模型，尚非神经语言模型。
后续联想默认关闭，上屏后不会显示预测候选；可在星际拼音设置中开启。开启后，
已确认文字的上下文可生成下一词联想，只有再次选择才提交；
焦点/控件变化、导航和直接英文输入清除该上下文。

学习仅在内核接受 COMMIT 回复后记录，拒绝、重复回复和取消不计数。
这里的“接受”指内核消息提交成功，不代表应用已经确认处理。
记录选中字词、整段拼音/文本、前词及选择计数，不保存原始按键日志。
用户模型最多 1536 条，每条拼音键最多 191 字节、文本最多 255 字节，
超出单条容量的整句仍提交并学习可容纳的分词。模型以有界频次、逻辑时间衰减和淘汰控制大小；
模型校验失败会丢弃该快照中的模型数据。词库频次作为默认排序，
学习使用户常选的同音词逐步前移。
“星际拼音设置”可关闭/开启后续联想、学习、中文标点，切换当前语言或清除学习记录；
关闭后保留已有数据，暂停其排序加权，也不再新增学习；重新开启后恢复使用。

## 私有学习存储（7485）

所有请求使用 `XImeUserData`，版本 2。内核从当前登录账户和角色推导身份与路径，
结构中没有用户名称或文件路径。`buffer` 是当前进程地址，单个模型上限 1 MiB。
输入法的 id 留空或填自身 ID；专用设置只能指定产品策略中绑定的自身 ID（或留空）。
控制中心无学习数据及偏好操作权限，专用设置不能读写模型负载，也不能选择/删除输入法。

| operation | 允许调用者 | 语义 |
| --- | --- | --- |
| `XIME_DATA_INFO`（0） | 当前输入法、设置 | 返回 enabled、generation、length；不返回模型 |
| `XIME_DATA_LOAD`（1） | 当前输入法 | 按 capacity 读取模型；空间不足返回 `-ENOSPC` 并给出所需 length |
| `XIME_DATA_SAVE`（2） | 当前输入法 | 保存 length 字节，必须携带当前 generation |
| `XIME_DATA_CLEAR`（3） | 设置 | 清空记录并增加 generation，保留所有选项 |
| `XIME_DATA_SET_ENABLED`（4） | 设置 | 按 `XIME_DATA_ENABLED` 设置开关并增加 generation |
| `XIME_DATA_STATUS`（5） | 当前输入法 | 查询本 session 最后一次异步保存，不访问 VFS |
| `XIME_DATA_SET_OPTIONS`（6） | 专用设置 | 按 flags 保存所有开关；携带当前 generation，过期返回 `-ESTALE` |

没有新增 XAPI 编号，仍使用 7485、96 字节的 `XImeUserData`。
星际拼音 INFO/LOAD 的 flags 返回 `XIME_DATA_ENABLED`（1，默认开）、
`XIME_DATA_PREDICTION`（8，默认关）和 `XIME_DATA_PUNCTUATION`（16，默认开）。
SET_OPTIONS 原子更新所有选项，保留模型；清除只清模型，保留选项。
SAVE 可传 `XIME_DATA_ASYNC`，
内核复制模型后排队，由独立 `ime-learning` 线程写入；STATUS 返回
`XIME_DATA_PENDING` 表示排队或执行中，完成后返回保存结果。
全局最多一个未完成保存，忙时 `-EAGAIN`；每次请求应重新清零 flags，
不要将返回的 PENDING 位当作输入标志复用。
同步 SAVE 仍可使用，但内置引擎用异步快照避免磁盘等待阻塞键盘回复。

星际拼音的设置与学习快照位于
`/config/xingji-pinyin/users/u<hex(account)>.0` 和 `.1`，按账户隔离；
这是本组件明确采用的 `/config` 例外约定。其他输入法仍使用
`/users/<account>/ime/e<hex(IME ID)>/u<hex(account)>.0` 和 `.1`。
十六进制编码避免 FAT 大小写和尾随点别名导致不同 ID 共用模型。
两个槽包含版本、长度、开关、generation、serial、校验和及模型负载。
V2 存储头保留 V1 的 40 字节大小，原保留字段保存不透明选项位；V1 读取时使用产品策略的默认值。
首次读取且新位置无有效槽时，将旧位置最新有效快照复制并验证两个新槽，成功后移除旧快照；
失败保留旧文件供重试，不自动改动其他输入法的数据。
读取选最新有效槽，写入旧槽并读回验证。CLEAR 同时尝试清空另一个槽。
清空/切换开关后重置输入上下文，旧 generation 的延迟保存返回 `-ESTALE`，
不能恢复已经清除的记录。账户切换撤销引擎会话，模型不跨账户共享。

普通应用、注册后普通启动的输入法及设置程序均不能直接访问配置/学习目录；
已绑定引擎只能通过该接口读取自身模型，不能清空或改开关。
路径、解析后节点、FAT 长短名及链接同样受 VFS 保护，账户目录锚点禁止替换。
可信内核目录初始化在当前线程限定范围内运行，普通应用不获得相同范围。
`/apps/xingji-pinyin` 下的程序受保护，专用设置权限由加载的受保护路径赋予，
复制到其他位置的程序不会得到该权限。设置只能管理自身 ID，不获得控制中心的注册管理角色。

学习模型在确认提交后及空闲批次保存；焦点变化不会抹掉尚未保存的内存记录。
进程突然退出可能丢失最近尚未排队的记录。双槽可恢复有效快照，
仍不保证任意物理掉电下的原子性；关闭学习后不积累新的计数。

## 内核、图层和配置

`OpenXJ380` 保留按键拦截、会话/焦点校验、消息路由、进程能力、VFS 保护及
有界的双槽存储和异步保存。内核不匹配输入法产品名称、拼音专属 ID/路径或 JSON 字段，
也不解释联想、标点等产品选项。

`graphics/ime/platform.cpp` 是 XJ380 的产品层，随 `graphics.sys` 加载并运行在内核态。
它负责 `/settings.json` 的字段解析与事务恢复、默认安装项、旧程序路径迁移，
并通过 `input_method_platform.h` 描述管理程序、输入法及其设置程序、私有目录模板、
受保护路径、选项掩码和默认值。输入法引擎及其设置 GUI 仍是用户态程序。
可信模块在启动用户程序前一次性安装描述表；安装过程不分配内存、不访问 VFS、
不等待锁，表和回调保持驻留。没有产品层时，输入法配置 API 返回 `-ENODEV`，按键保持直接投递。

内核按表验证身份和范围：一个设置程序只能管理自己的 ID，不能读取模型、切换或删除其他输入法。
描述表不能从 XAPI 设置，安装后不能替换；保留 ID 只能由表中绑定的程序注册。
路径规则支持单个目录分量通配符，并保护祖先目录及 FAT 长短名、链接和代理目标。
储存层只解释通用 enabled/generation/serial 等元数据，其余选项按描述表作为不透明位保存。
当前 XAPI 编号、用户态结构体大小和磁盘存储格式保持不变。

`OpenXJ380/kernel/syscall/message.cpp` 在消息投递前进入内核管理器。
IRQ 路径仅捕获有界按键记录，图形工作线程执行拦截、投递和渲染。
普通绘图层之上为输入法层（预留层 32765），其上为鼠标；创建新窗口或通知
也会维持这一顺序。候选点击先于普通窗口的激活处理。

产品层将输入法注册信息保存在根 `/settings.json` 的 `input_method` 成员中：

```json
{
  "input_method": {
    "version": 1,
    "active": "xingji.pinyin",
    "mode": "zh",
    "installed": [
      {"id": "xingji.pinyin", "name": "星际拼音", "executable": "/apps/xingji-pinyin/inmeth_pinyin.elf"}
    ]
  }
}
```

其他根成员按原始 JSON 文本保存，包括大整数。配置限制 32 KiB、嵌套深度 24。
更新时写入并读回校验备份、重做记录及目标文件；启动时恢复有效重做记录或备份。
两个辅助文件为 `/settings.json.ime-new`、`/settings.json.ime-backup`。
当前 FAT 接口不提供原子替换；该恢复机制不能保证任意物理掉电情况下的原子性。

VFS 同时检查路径、解析后的节点、链接目标及 FAT 长短文件名标记。
普通应用通过 XAPI/POSIX 的读取、写入、创建、删除、改名、截断、映射等入口
不能访问这三个配置文件；也不能借助普通挂载或原始块设备绕过文件保护。
FAT 内部块 I/O 使用仅限当前内核调用线程的存储访问范围。
配置写入范围同样只在当前内核事务线程有效，结束即撤销。
设置程序本身也没有直接访问配置文件的权限；管理操作使用受限 XAPI。
`/apps/system/ctrlmenu/ctrlmenu.elf` 及其祖先目录受替换保护，普通启动/复制的程序
无法取得系统启动设置程序的管理角色。
这些保护覆盖本实现的文件/输入法接口；不代表已审计整个操作系统的安全隔离。

## 验证范围与限制

`tests/test_input_method.py` 使用 ASan/UBSan 执行实际拼音引擎、UTF-8 编解码、
内核安全边界、产品配置后端及内核会话管理代码。会话测试使用任务/时钟/用户拷贝适配器，
不能替代真实调度器或窗口生命周期的运行测试。
`tests/test_recoverable_mutex.py` 执行真实互斥锁实现，检查活线程、已标记死亡但
仍在 CPU 上执行的线程都不会被夺锁，离开 CPU 的死亡线程才允许恢复。
图像解码、任务栏绘制及输入法服务使用这一受限恢复方式；普通互斥锁保持原语义。
`tests/ime_runtime_probe.cpp` 是供一次性镜像使用的访客测试程序，
会尝试受保护文件访问及注册权限，并将结果写到 `/users/ime-probe.txt`。

`tests/ime_decoder_harness.cpp` 测试整句、强制音节边界、词频/学习排序、
部分确认/撤销、下一词联想、长提交、翻页及过期点击。
`tests/test_ime_user_store.py` 对实际存储及 VFS 保护代码执行 ASan/UBSan，
覆盖账户隔离、双槽恢复、开关、异步保存与清空代际冲突。
索引生成不需要网络或第三方 Python 包。

### 首版验证记录（2026-10-23）

- `python3 tools/gen_ninja.py --out build.ninja` 和 `ninja -f build.ninja all` 完成。
- 输入法 4 项行为测试、锁恢复 1 项行为测试通过，使用 ASan/UBSan。
  构建图 28 项及控制中心启动生命周期 1 项回归通过。
- 全量 unittest 已执行的 43 项测试通过；`test_makefile_logs` 在类初始化时因
  仓库没有根 `Makefile` 报错，该项仍需迁移到 Ninja，不能将全量测试报告为全通过。
- 一次性 FAT 镜像内的权限探针 35 项通过，包含长名/大小写/短名访问、截断、
  POSIX/XAPI 改名、失败改名保留源文件、注册幂等、禁止越权绑定/选择/卸载。
- QEMU（4 CPU、2 GiB、PS/2）完成 GUI 登录，输入“你好中国ABCXYZhello”，
  其中 XYZ 使用 Caps Lock，验证空格/鼠标选词、中英文切换、整字删除；
  浏览器验证地址栏长中文裁剪、查找框候选定位及 UTF-8 退格。
- 设置界面验证选择/直接输入/移除，移除后重启不会自动重装；手动运行可重新注册。
- 最终桌面回归连续启动 15 个文件管理器，再打开控制中心，窗口正常绘制；
  GDB 读取四个 CPU 的调度禁用深度均为 0，调度启动门开启。
  USB 实机键盘/鼠标没有单独验证。

截图、串口日志及访客权限报告保留在宿主 `/tmp/xj380-ime-smoke/`。
测试没有写入仓库原有的 `XJ380.img`。

### 第二阶段验证（2026-10-23）

- v1/v2 ABI、内核会话、配置恢复、UTF-8 和整句/学习测试 5 项通过（ASan/UBSan）。
- 私有学习存储行为测试 1 项通过（ASan/UBSan），包含启动失败与清空时延迟保存。
- `python3 tools/gen_ninja.py --out build.ninja`、`ninja all` 完成。
  构建图 28 项、控制中心生命周期和互斥锁恢复回归通过。
- 本轮执行的 49 项 unittest 回归通过；执行时排除了上述仍依赖缺失根
  Makefile 的旧 `test_makefile_logs`，不将其报告为通过。
- 从相同原始数据在另一目录离线再生成，索引逐字节一致；所有来源 SHA-256 校验通过。
- QEMU（4 CPU、2 GiB、PS/2）完成 GUI 登录，验证“你好中国”整段转换、
  横向 1–9 候选、鼠标箭头翻页、英文及 Caps Lock 直接输入、下一词联想。
- 首次 `shishi` 以“实施”为首项，选择“事实”一次后升至首项；重启后仍为首项。
  关闭学习回到默认排序，重新开启后清空，恢复默认排序；再次重启后旧记录没有复现。
- 清空后的两个磁盘槽均为 generation 4，旧“事实”记录已移除；
  后续正常输入只留下新的“你好”“中国”记录。后台 `ime-learning` 线程实际完成
  异步保存（job state=3，result=0），服务和存储互斥锁均释放，四核调度禁用深度为 0。
- 一次性镜像权限探针 60 项通过，覆盖配置/学习目录的 POSIX 与 XAPI 访问、改名、
  链接、目录替换、注册不提权、v2 越权绑定和全部学习操作拒绝。
- 连续启动 15 个文件管理器，15 个进程及其窗口消息线程均存在，控制中心仍可打开并正常绘制。
  GDB 确认调度启动门开启，四核调度禁用深度均为 0，输入法服务和存储锁均未持有。

本轮截图、串口、权限报告和学习快照在 `/tmp/xj380-ime-v2-smoke/`，
宿主回归日志在 `/tmp/xj380-ime-v2-*.log`；未写入仓库原有 `XJ380.img`。
USB 实机输入设备尚未单独验证。

### Shift 切换与中文标点验证（2026-10-26）

- 生成 Ninja 构建图并完成 `ninja all`；输入法 5 项行为测试和私有存储 1 项测试通过（ASan/UBSan）。
- 会话测试覆盖单按 Shift、重复 Shift、先按住其他键、Shift 组合键、焦点切换、
  密码输入框、英文直通、连续切换时的事件顺序、切换保存失败及气泡超时。
- 解码测试覆盖中文标点、引号配对、`xi'an` 音节边界、选词加标点、部分确认后的
  整段加标点、联想候选不自动上屏，以及英文/Caps Lock/快捷键原样投递。
- 一次性 QEMU 镜像（4 CPU、2 GiB）完成账户创建、重启登录、文件管理器和文本编辑器启动。
  左/右 Shift 均可切换，光标旁显示“中”/“ABC”气泡，约 0.9 秒自动消失。
- PS/2 和热插入的 USB HID 键盘均完成实际输入；保存文件后逐字节核对 UTF-8 内容为：

  ```text
  Hello, world!
  你好，中国！ ASCII, ok?
  测试。 USB, ok!
  “你好，”
  ```

- 最终运行通过 QMP 正常退出。截图、磁盘副本、串口及保存文本的核对结果位于
  `/tmp/xj380-ime-shift-smoke/`；没有修改仓库原有的 `XJ380.img`。USB 实机尚未验证。

### 独立设置与目录迁移验证（2026-10-28）

- 生成 Ninja 构建图并完成 `ninja all`；本轮选择的 36 项回归通过，包含输入法及
  文本编辑器 6 项、私有存储 1 项、构建图 28 项和互斥锁恢复 1 项。
  行为测试使用 ASan/UBSan；本轮没有执行整个仓库的测试集。
- 基础镜像与安装器临时根目录均生成 `/config/xingji-pinyin/users`，
  应用安装在 `/apps/xingji-pinyin`。
- 一次性 QEMU 镜像（4 CPU、2 GiB）完成旧注册路径与 v1 学习数据迁移。
  迁移后模型内容与旧快照逐字节一致，“事实”的学习排序保留；两个新槽校验成功后
  旧槽才删除。真实访客权限探针 73 项通过。
- 独立设置程序验证后续联想、学习和中文标点开关，联想默认关闭，开启后正常出现。
  重启后开关保持；标点关闭时实际输入 `你好,中国!`，汉字仍正常转换。
- 清除学习保留三个开关；磁盘双槽均变为长度 0、generation 10，重启后记录没有恢复。
  手动启动输入法主体可打开独立设置，多个设置窗口可正常使用。
- 修复文本编辑器空选区锚点导致连续上屏首字被替换的问题，并增加失败保留选区、
  替换非空选区和连续 UTF-8 输入回归。Shift 提示在真实窗口显示为白色胶囊，
  截图实测高度 24 px、圆角半径设为 12 px，按原超时自动消失。
- 控制中心验证输入法选择入口，随后将该区域从设备页移至语言页；最终 QMP 正常退出。
  最后读取磁盘最新槽为
  generation 12、模型长度 0，学习和中文标点开启、后续联想关闭。

本轮截图、磁盘副本、串口、迁移快照及权限报告保留在
`/tmp/xj380-ime-settings-smoke/`；没有修改仓库原有的 `XJ380.img`。
USB HID 输入在 QEMU 中验证，真实硬件尚未验证。

### 内核与产品策略拆分验证（2026-10-28）

- `ninja all` 完成；输入法 6 项、私有存储 1 项、构建图 28 项相关回归通过。
  行为测试使用 ASan/UBSan，构建图检查产品配置后端仅进入 `graphics.sys`。
- 使用另一组输入法 ID、程序路径、账户目录模板及选项位 128，验证通用身份绑定、
  私有存储、选项保存和清空；验证拒绝未受保护的设置程序和重复替换平台表。
  两个设置程序分别只能管理各自 ID，复制程序不能继承权限。
- 实际产品后端覆盖 JSON 原文保留、日志恢复、首次安装及旧可执行文件路径迁移，
  迁移保留直接输入状态；通用 VFS 测试覆盖祖先目录、组件边界及多层 FAT 名称别名。
- 一次性 QEMU 镜像（4 CPU、2 GiB、USB HID）完成启动登录，访客权限探针 73 项通过。
  独立设置可保存联想开关和切换语言；中文转换、中文标点、Shift 英文直通及控制中心语言页正常。
- 链接符号确认 JSON 字段解析和产品安装策略位于 `graphics.sys`，核心内核没有这些实现。
  最终 QMP 正常退出；磁盘最新学习快照为 generation 14、负载 1064 字节，
  学习与中文标点开启、后续联想关闭，原注册路径及当前选择保留。

本轮日志、截图、权限报告和磁盘副本在 `/tmp/xj380-ime-platform-smoke/`，
宿主验证日志为 `/tmp/xj380-ime-platform-*.log`。仓库原有的 `XJ380.img` 未改写；
真实硬件尚未验证。
