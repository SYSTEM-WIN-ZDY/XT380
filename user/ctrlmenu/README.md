# XJ380 控制中心

`ctrlmenu` 是 XJ380 的全屏控制中心应用，程序路径为
`/apps/system/ctrlmenu/ctrlmenu.elf`。它提供主页、应用陈列柜和控制台三个顶层区域；
控制台中的页面和大部分行项目由 `resources/ctrlmenu.settings` 驱动。

## 目录与职责

| 文件 | 作用 |
| --- | --- |
| `ctrlmenu.cpp` | 程序入口、全屏窗口创建、消息循环和顶层消息分派 |
| `cm_graph.cpp` | 背景、主页、应用陈列柜、时间显示、设置 JSON 和临时编辑框 |
| `cm_settings.cpp` | `ctrlmenu.settings` 解析、控制台布局、控件创建、动态值和 action 分派 |
| `cm_wifi.cpp` | 无线扫描结果、连接状态和遮蔽密码弹窗 |
| `cm_processp.cpp` | 顶部区域切换、鼠标点击和滚轮消息路由 |
| `cm_appearance.h` | 壁纸文件选择、预置壁纸和恢复默认壁纸的实现片段 |
| `cm_proto.h` | 控制中心内部接口和共享数据结构 |

`cm_appearance.h` 由 `cm_settings.cpp` 包含，不能作为独立源文件编译。

## 启动方式

桌面 Dock 通常直接运行 `/apps/system/ctrlmenu/ctrlmenu.elf`。程序也接受以下启动参数：

| 参数 | 启动后行为 |
| --- | --- |
| `shortdock-open-settings` | 打开控制台区域 |
| `shortdock-open-graphics` | 打开控制台的外观页面 |
| `shortdock-open-about` | 启动关于 XJ380 页面，然后退出当前控制中心进程 |

控制中心使用 `XWIN_FULL_SCR` 创建全屏窗口。窗口创建失败时会短暂重试；仍然失败则直接退出，避免继续使用无效窗口句柄。

构建单个应用：

```bash
./ninja -f build.ninja out/ctrlmenu.elf
```

构建并写入磁盘镜像：

```bash
./ninja -f build.ninja vdisk
```

## 当前页面

页面定义在 `resources/ctrlmenu.settings`，构建镜像时会复制到
`/system/resources/ctrlmenu.settings`。当前页面包括：

- **系统**：系统版本、内核版本、CPU 型号、CPU 核数、运行时间、内存和分辨率。
- **网络**：先显示无线网卡状态与附近热点，可扫描、选择热点并连接或断开；输入密码时可勾选
  是否在开机时自动连接该网络。下方保留有线和
  IP 设置，包括当前 IP、网关、DNS、DHCP/静态配置、重新连接和运行状态。
- **外观**：深色模式偏好开关、任务栏和快捷栏背景透明度、桌面壁纸、控制中心和登录背景、文件浏览选择、预置壁纸和恢复默认。
- **应用**：读取用户 `runfile.dat`，显示文件扩展名对应的默认应用并支持修改路径。
- **时间与位置**：当前时间、整小时和半小时的时区调整。
- **设备**：鼠标滚轮反转、指针速度、双击最大间隔，以及键盘布局、重复率、重复延迟和长按判定时间。
- **语言**：按固定顺序显示七种语言的原生下拉选择。尚未填写的译文沿用现有文案。
- **用户**：当前登录账户的用户名、账户类型、七项账户权限，以及修改当前账户密码。
  这是“控制台”左侧的新分类。改密弹窗先验证当前密码，再要求输入并确认新密码；
  密码采用应用内掩码输入，不进入普通设置编辑器或原生明文文本框。

账户迁移、哈希存储、加密认证及写入失败语义见 [账户安全](../../docs/ACCOUNT_SECURITY.md)。

## 页面配置文件

配置文件使用 UTF-8 编码，每行一条声明，字段用 `|` 分隔。空行和以 `#` 开头的行会被忽略。
页面必须先声明：

```text
page|页面标识|侧栏标题
```

同一页面下的项目会按文件顺序垂直排列。支持的项目类型如下：

| 形式 | 含义 |
| --- | --- |
| `h1|文字` | 页面主标题 |
| `h2|文字` | 分组标题 |
| `h3|文字` | 小标题 |
| `text|文字` | 说明文字 |
| `value|名称|值` | 只读键值行 |
| `button|名称|值|按钮文字|action` | 带按钮的操作行 |
| `input|名称|值|按钮文字|action` | 文本输入行 |
| `switch|名称|说明|状态值|action` | 开关行 |
| `dropdown|名称|@设置键|数值=文字;数值=文字|action` | 原生下拉选择行 |
| `divider` | 分隔线 |
| `space|像素` | 空白区域 |
| `dynamic|default_apps` | 默认应用动态列表 |
| `dynamic|wifi` | 无线状态、热点列表与连接操作 |
| `dynamic|network_status` | 网络运行状态动态列表 |

文字支持中英文并列写法：

```text
text|查看当前网络状态。^View the current network status.
```

控制中心根据当前语言选择 `^` 前后的文本。没有 `^` 时，两种语言使用同一段文字。
`tr:稳定标识` 使用统一翻译目录，例如 `tr:settings.language`；目录和并行适配约定见
[多语言框架](../../docs/I18N.md)。

### 下拉选择

```text
dropdown|显示语言^Display Language|@language|0=简体中文;1=English (United States);2=微软式中文;3=繁體中文（台灣）;4=日本語;5=Français;6=Deutsch|language
dropdown|示例^Example|@sample|10=关闭^Off;42=开启^On|number
```

第三个字段绑定当前用户的数值设置。选项使用 `;` 分隔，每项由唯一非负整数、`=`、
显示标签组成；数值与选项索引分开，例如第二行保存 10/42。标签支持已有 `中文^English`
格式和 `tr:` 标识，标签中不能包含配置分隔符 `|`、`;` 或换行。

`language` 操作仅用于 `@language`，保存语言编号并刷新界面；`number` 操作保存绑定的
普通数值偏好，不额外执行硬件设置操作。点击外部或 Esc 取消、重复选择、无效索引不会写设置；
保存被拒绝或失败时重画并恢复已保存的值。旧 `language_zh`/`language_en` 按钮操作继续兼容。

下拉框与按钮、输入框和开关一样随完整绘制事务提交，配置不保存内核指针或原生控件实例。

### 动态值

以 `@` 开头的值会在绘制时解析。当前内置动态值如下：

| 动态值 | 内容 |
| --- | --- |
| `@os_version` | 操作系统发行版本 |
| `@system_version` | 系统构建版本 |
| `@kernel_version` | 内核版本 |
| `@cpu` | CPU 型号 |
| `@cpu_count` | CPU 核数 |
| `@uptime` | 运行时间，显示为天、小时和分钟 |
| `@memory` | 内存容量 |
| `@resolution` | 当前屏幕分辨率 |
| `@current_time` | 当前本地时间 |
| `@timezone` | 当前 UTC 偏移，包括半小时分钟部分 |
| `@language` | 当前语言 |
| `@memory_mb` | 是否用 MB 显示内存的设置值 |
| `@show_hardware_usage` | 是否显示桌面硬件利用率的设置值 |
| `@dark_mode` | 深色模式偏好，默认关闭，目前仅保存设置 |
| `@wheel_reverse` | 是否反转滚轮的设置值 |
| `@keyboard_layout` | 当前键盘布局（US 或 Dvorak） |
| `@keyboard_repeat_rate` | 键盘重复率（Hz） |
| `@keyboard_repeat_delay` | 键盘重复延迟（ms） |
| `@keyboard_long_press` | 键盘长按判定时间（ms） |
| `@mouse_pointer_speed` | 鼠标指针速度百分比 |
| `@mouse_double_click` | 鼠标双击最大间隔（ms） |
| `@background` | 桌面壁纸路径 |
| `@ctrlmenu_background` | 控制中心和登录界面背景路径 |
| `@network_address` | 当前 IPv4 地址 |
| `@network_netmask` | 当前 IPv4 子网掩码 |
| `@network_gateway` | 当前网关 |
| `@network_dns` | 当前 DNS |

未被特殊处理的 `@名称` 会从当前用户的设置 JSON 中读取同名键。动态值只负责显示；
修改设置必须通过受控的 action 完成。

### action

`button`、`input` 和 `switch` 的最后一个字段是 action 名称。action 由
`cm_settings.cpp` 或 `cm_appearance.h` 显式分派，当前支持的主要 action 包括：

| action | 作用 |
| --- | --- |
| `network_dhcp` | 写入 DHCP 网络配置 |
| `network_reconnect` | 重新写入 DHCP 配置，触发网络重新连接 |
| `network_dns_auto` | 恢复自动 DNS |
| `network_static_apply` | 读取静态 IP、子网掩码、网关和 DNS 输入框并写入配置 |
| `timezone_plus` / `timezone_minus` | 调整一小时的时区偏移 |
| `timezone_plus30` / `timezone_minus30` | 调整半小时的时区偏移 |
| `language_zh` / `language_en` | 切换界面语言 |
| `edit_background` | 编辑桌面壁纸路径 |
| `edit_ctrlmenu_background` | 编辑控制中心和登录界面背景路径 |
| `ctrl_wallpaper_1` / `ctrl_wallpaper_2` | 使用控制中心预置背景 |
| `ctrl_wallpaper_default` | 恢复控制中心默认背景 |
| `wallpaper_1` / `wallpaper_2` / `wallpaper_3` | 使用桌面预置壁纸 |
| `wallpaper_default` | 恢复桌面默认壁纸 |
| `toggle_wheel_reverse` | 更新全局滚轮反转设置 |
| `toggle_keyboard_layout` | 在 US 和 Dvorak 键盘布局之间切换 |
| `apply_keyboard_repeat_rate` | 应用键盘重复率 |
| `apply_keyboard_repeat_delay` | 应用键盘重复延迟 |
| `apply_keyboard_long_press` | 应用键盘长按判定时间 |
| `apply_mouse_pointer_speed` | 应用鼠标指针速度 |
| `apply_mouse_double_click` | 应用鼠标双击最大间隔 |

输入行的 action 可以作为输入项标识。例如网络页使用
`network_address_input`、`network_netmask_input`、`network_gateway_input` 和
`network_dns_input`，静态配置 action 会按这些标识读取对应输入框。新增输入项时必须保证
标识唯一，且在对应 action 中明确读取，不能让配置文件直接调用任意系统调用。

## 设置与运行时文件

用户设置保存在：

```text
/users/<用户名>/settings.json
```

常用键包括 `background`、`ctrlmenu_background`、`timezone_minutes`、`language`、
`memory_mb`、`show_hardware_usage`、`wheel_reverse`、`keyboard_layout`、
`keyboard_repeat_rate`、`keyboard_repeat_delay`、`keyboard_long_press`、
`mouse_pointer_speed`、`mouse_double_click` 和 `dark_mode`。缺少的键会在读取时使用代码中的
默认值。

`dark_mode` 是布尔值，默认 `false`。外观页的开关通过通用开关逻辑保存该偏好，
目前不改变桌面、窗口或应用的配色。

`taskbar_alpha` 和 `shortcut_bar_alpha` 分别是任务栏和快捷栏的背景 Alpha。可在外观页输入 `0–255` 的整数并点击“应用”。
`0` 为完全透明，`255` 为完全不透明，缺省为 `125`。设置按账户保存，桌面运行时会更新背景。

`mouse_double_click` 以毫秒保存，缺省为 `1000`，有效范围为 `100–2000`。两次点击间隔必须
严格小于该值，默认即小于 1 秒，恰好 1 秒不算双击。数值越大，两次点击允许的间隔越长。
图形输入层、桌面图标、文件管理器和图片查看器使用相同默认值、范围和严格小于的判定；
已经保存的有效设置（包括旧的 `2000`）会保留。

键盘布局默认是 US。重复率、重复延迟和长按判定时间由键盘驱动使用；长按达到阈值时，
内核向当前窗口发送 `MSG_KEYLONGPRESS`。鼠标指针速度和双击最大间隔由图形输入层使用。

无线网络使用 XNet Wi-Fi 控制接口。仅在网络页打开时更新状态；热点显示名称、BSSID、
安全类型和可用的信号数据。手动连接需要更改设置（CS）权限，密码只用于本次连接，
不写盘。当前可连接 Intel Wireless-AC 8260 上的 WPA2-Personal/CCMP 热点。已连接时
可从上一次扫描结果切换热点；要重新扫描，请先断开。无线状态会单独显示是否取得 IPv4 地址。

现有 IP 设置使用 netserver 导出的运行时文件：

```text
/run/NetworkManager/status
/run/NetworkManager/ipv4
/run/dns/server
```

控制中心从 `status` 读取当前网络信息；DHCP、静态 IPv4 和 DNS 覆盖则写入另外两个配置文件，
由 netserver 应用于当前选中的网络接口。

## 刷新与控件生命周期

消息线程只向有界事件队列发布事件，主线程处理 UI 状态和绘制。相邻同方向滚轮事件合并，
反向滚动保持顺序，避免在列表边界处错误抵消。每批输入处理完后最多提交一帧。

所有页面内容通过 `xapi_BeginPaint` 在私有 surface 上绘制，调用 `xapi_PaintControls` 准备完整
原生控件列表，最后由 `xapi_EndPaint` 一并发布像素和控件布局。提交失败保留待刷新状态重试，
不能退回直接绘制窗口 sheet。时钟仅重画时钟区域，滚动仅重画右侧内容和滚动条。

控件使用窗口内稳定的 key。原生输入框在仍然可见时保留 ID、文本、光标、选择和焦点；显式
更新配置字段时使用 `XPAINT_CONTROL_RESET_TEXT`。输入或原生拖动在绘制期间改变状态会使该帧
失效重试，避免旧画面覆盖新输入。原生键入、开关和拖动也先在小区域私有画布中绘制，
再原子发布该控件的像素。页面切换或移出视口前，应用保存输入框文本。

`cm_clear_controls()` 只同步编辑数据；实际控件的移除和替换随下一帧一起发布。滚动条不会
重复注册，开关在每个内容帧中都会重新绘制。默认应用列表和网络状态按页面更新时读取一次，
滚动复用该快照；按钮、开关主题在图形模块中缓存解码结果。

## 扩展控制中心

新增一个只读显示项时，通常只需：

1. 在 `resources/ctrlmenu.settings` 增加 `value` 或 `dynamic` 行。
2. 如果使用新的 `@名称`，在 `cm_resolve_value()` 中实现解析。
3. 重新构建 `out/ctrlmenu.elf` 和磁盘镜像。

新增可写设置时，还需要：

1. 为输入框、按钮或开关分配唯一的 action/状态键。
2. 在 `cm_settings.cpp` 或 `cm_appearance.h` 中实现受控分派。
3. 在保存设置后刷新页面，并处理控件复用或清理。
4. 对网络、壁纸、默认应用等外部文件操作检查路径和写入结果。

控制中心依赖 XAPI、X3API、`xapi_FileDialog`、文本框、按钮、开关和滚动条组件；
修改公共控件实现时，应同时验证其他用户程序对这些组件的使用。
