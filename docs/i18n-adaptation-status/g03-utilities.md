# G03：日常工具与输入法界面

状态：编译、链接通过；日期时间共享格式能力和最终多语言布局验收待主会话处理。**未执行功能测试，待主会话统一验收**。

## 范围与资源

- 修改 `user/calc/calc.rs`、`user/taskmgr/taskmgr.cpp`、`user/calendar/calendar.cpp`、`user/alarmclock/alarmclock.cpp`、`user/xjver/xjver.rs`、`user/texter/texter.cpp`、`user/inmeth_pinyin/main.cpp` 和 `user/inmeth_pinyin/settings.cpp`。没有修改子模块、输入法引擎、词库、候选词、学习模型或生成文件。
- 每种语言各有同名应用片段：`translations/{zh_CN,en_US,zh_MS}/{calc,taskmgr,calendar,alarmclock,xjver,texter,pinyin_settings,pinyin_ui}.json`。各片段 key 数分别为 2、46、28、62、8、26、29、1，共 202；逐片段中英 key 集合一致，zh_MS 全部复制相应中文。其余四种语言未增加译文。
- 原有中英界面文案按上下文 key 查询；拼音注册名称 `pinyin_ui.name` 只有中文原文，中英均保留“星际拼音”，英文待补译。`alarmclock.hour_decrease`、`hour_increase`、`minute_decrease`、`minute_increase` 只有原有 `-H`、`+H`、`-M`、`+M`，后续翻译时需确认适合各语言的缩写。`taskmgr.cpu` 是通用技术缩写，`alarmclock.elapsed_format` 和 `alarmclock.repeat_separator` 是原样保留的格式/分隔符，并非待补自然语言译文。
- 日历的月份标题按月提供带年份的格式 key，星期各自提供 key；闹钟重复日、仅一次/每天、圈次格式、计时格式和小时/分钟调整按钮均有资源入口。中英原显示顺序和格式参数保持不变。Rust 直接使用现有 `tr_key_lang`，不依赖英文原文别名。

## 剩余硬编码和限制

- 闹钟的 `HH:MM`、当前时间 `HH:MM:SS` 仍是固定数字格式；计时格式虽已进入资源，但通用日期、数字、时区和参数重排能力仍需主会话统一设计。日历按月格式是当前不支持位置参数时的局部适配，并不是完整的区域日期格式实现。任务管理器的数值单位、数值拼接及图表刻度仍为固定格式，交主会话评估共享格式能力。
- 计算器数字与运算符、任务管理器的 PID/TID/CPU%、K/M 单位和排序箭头、编辑器的 UTF-8、用户文件内容和路径、输入法 ID `xingji.pinyin`、文件路径、注册和系统 ABI 字段、版权声明及版本数据属于符号、数据、协议或专有标识，保留原义。静态初始化中的中文状态在显示前由当前语言状态覆盖。
- 固定尺寸区域、状态缓存及截断对较长新译文仍需统一验收，尤其拼音设置、闹钟重复日、任务管理器摘要与计算器错误显示。状态字符串复制已改为有界操作，但多字节截断及文字溢出仍需配合共享文字布局能力检查。普通应用沿用原有语言刷新时机；拼音注册显示名在进程注册时读取语言。

## 编译和静态检查

- 持有 `/tmp/xj380-i18n-build.lock` 的同一进程发布三语言片段，然后执行 `./ninja -f build.ninja i18n` 和 `./ninja -f build.ninja out/calc.elf out/taskmgr.elf out/calendar.elf out/alarmclock.elf out/xjver.elf out/texter.elf out/inmeth_pinyin.elf out/pinyin_settings.elf -j4`。最终构建退出码 0，全部八个目标编译/链接成功；日志 `/tmp/xj380-i18n-G03-build-final.log`。Rust 的 calc 和 xjver 各有原有未使用 `xapi_SetWindowTitle` 警告。
- 首次和第二次预检提示 `build.ninja was refreshed; rerun ninja`，分别退出 1；日志 `/tmp/xj380-i18n-G03-build.log`、`/tmp/xj380-i18n-G03-build-retry.log`。之后按提示重试成功。最终排版改动后的同锁增量编译退出 0，日志 `/tmp/xj380-i18n-G03-build-format.log`。
- 片段 key 集合和 zh_MS 对应值做了静态检查；`git diff --check` 对本组源码退出 0。没有执行应用、宿主行为测试、QEMU、截图或镜像制作。

## 交主会话处理

- 统一日期/时间与数字格式接口，包括可本地化参数顺序、时间格式、单位和重复计划列表；避免各应用继续维护语言判断或重复表。Rust 公共运行时与公共文字布局/UTF-8 安全截断能力由主会话维护，本组没有修改共享文件。
- 统一检查资源长度、控件命中区和文字布局、语言回退、已打开窗口的刷新，以及输入法注册名称的切换时机。新译文留到最终翻译阶段。
