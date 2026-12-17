# XJ380 快捷键与键盘操作

本文汇总当前源码中实现的全局快捷键、原生文本控件和第一方应用键盘操作，包含启动菜单、登录和安装器。
应用内按键需要对应窗口或输入区域获得焦点；同一按键在不同应用中的含义以各节为准。
终端内第三方程序、网页脚本和 StardustUI 示例自行定义的按键由各自程序决定。

`Win` 表示键盘上的 Windows／Super 键，左右 Win 均支持；`+` 表示同时按下。
`←`、`→`、`↑`、`↓` 表示方向键。字母键按常用美式键盘标注；全局热键按物理键位识别，
切换 Dvorak 布局后仍使用对应的原始键位。

## 系统与窗口

| 快捷键 | 功能 | 生效条件或操作方式 |
| --- | --- | --- |
| 单按并松开 Win | 打开或聚焦控制中心 | 已登录的非 Root 用户；松键时触发，与其他键组合不会额外打开控制中心 |
| Win+R | 打开“运行”窗口 | 输入程序路径或命令后按 Enter 执行 |
| Win+Space | 打开或聚焦应用启动器 | 可输入名称搜索应用 |
| Win+D | 显示桌面／恢复之前隐藏的普通窗口 | 再按一次恢复；存在全屏应用时不生效 |
| Alt+Tab | 预览并切换窗口 | 按住 Alt，反复按 Tab 选择下一个窗口，松开 Alt 确认；存在全屏应用时不生效 |
| Win+Shift+S | 打开截图工具 | 进入截图选择界面 |
| Ctrl+Alt+L | 显示／隐藏串口日志叠加层 | 编译时启用 `DEVELOP_MODE_SERIAL_OUTPUT=1`；组合中不能额外按 Shift 或 Win，登录和安装器界面也可用 |

系统权限确认对话框显示时，全局快捷键和应用键盘输入会被拦截，确认操作使用对话框按钮。
Alt+Tab 当前只实现向后续窗口循环选择，Shift 不会改变循环方向。

实现：[键盘全局热键](../driver/ps2/keyboard.cpp)、[窗口切换与显示桌面](../graphics/window/windowm.cpp)、
[串口日志叠加层](../special/serial_overlay.cpp)、[权限对话框](../graphics/permissions.cpp)。

## 文本输入与剪贴板

以下剪贴板操作适用于原生 XAPI 文本框，以及已接入标准剪贴板的应用。
具体复制的是文本、像素还是文件，取决于当前应用；Busyterm 使用“终端”一节中的组合键。

| 快捷键 | 功能 |
| --- | --- |
| Ctrl+C 或 Ctrl+Insert | 复制所选内容 |
| Ctrl+X 或 Shift+Delete | 剪切所选内容 |
| Ctrl+V 或 Shift+Insert | 粘贴 |
| Ctrl+A | 全选，需应用支持全选操作 |

原生单行文本框还支持：

| 按键 | 功能 |
| --- | --- |
| ←／→ | 向前／向后移动光标；有选区时移到选区相应端点 |
| Home／End | 移到文本开头／末尾 |
| Shift+←／→ | 按字符扩展选区 |
| Shift+Home／End | 选择到文本开头／末尾 |
| Backspace | 删除选区或光标前的字符 |
| Delete | 删除选区或光标后的字符 |

密码框允许粘贴，但禁止复制和剪切；只读文本框允许选择和复制。
Tab 切换焦点、Enter 提交和 Esc 取消由具体界面处理，适用范围见各应用条目。

实现：[剪贴板路由](../graphics/clipboard.cpp)、[原生文本框](../graphics/components/text_input_box.cpp)。
接口及应用接入说明见 [剪贴板文档](CLIPBOARD.md)。

## 拼音输入法

Shift 切换模式在支持输入法的文本区域生效；选词和翻页按键在拼音输入或联想候选显示期间生效。

| 按键 | 功能 |
| --- | --- |
| 单按并松开左 Shift 或右 Shift | 切换中文／英文模式；与其他键组合使用 Shift 时不切换 |
| Space | 选择当前候选，通常为当前页第一项 |
| 1–9 | 选择当前页对应候选 |
| - 或 PageUp | 上一页候选 |
| = 或 PageDown | 下一页候选 |
| Backspace | 删除拼音；必要时退回前一个已锁定的拼音片段 |
| Esc | 取消当前拼音及候选状态 |
| Enter | 提交拼音原文 |
| Caps Lock 或大写字母 | 直接输入英文；存在未完成拼音时先提交原文 |
| v | 在拼音中表示 ü |
| ' | 在拼音中分隔音节，例如 `xi'an` |

Ctrl、Alt、Win 组合键沿快捷键路径处理。中文标点按中文模式转换；英文模式和 Caps Lock 下直接输入。
切换中英文时，未完成的拼音会先以原文提交。

实现：[拼音引擎](../user/inmeth_pinyin/engine.cpp)。完整说明见 [输入法文档](INPUT_METHOD.md)。

## 启动器与运行窗口

| 界面 | 按键 | 功能 |
| --- | --- | --- |
| 应用启动器 | 直接输入文字 | 搜索应用 |
| 应用启动器 | Backspace | 删除搜索文字 |
| 应用启动器 | ↑／↓ | 选择上一个／下一个搜索结果 |
| 应用启动器 | Enter | 启动所选应用或执行所选动作 |
| 应用启动器 | Esc | 关闭启动器 |
| 运行窗口 | Enter | 执行输入的命令 |
| 运行窗口 | Esc | 关闭运行窗口 |

运行窗口中的命令输入框沿用原生文本框的光标、选择和剪贴板按键。

实现：[启动器](../user/launcher/launcher.rs)、[运行窗口](../user/elfrun/elfrun.cpp)。

## 终端

### Busyterm

| 快捷键或按键 | 功能 |
| --- | --- |
| Ctrl+Shift+C | 复制鼠标选中的终端屏幕文字 |
| Ctrl+Shift+V | 将剪贴板文本写入终端输入；不会额外追加 Enter |
| Ctrl+A 至 Ctrl+Z | 向终端内程序发送对应控制字符 `0x01` 至 `0x1a` |
| Ctrl+Space 或 Ctrl+@ | 发送 NUL，`0x00` |
| Ctrl+[ | 发送 ESC，`0x1b` |
| Ctrl+\ | 发送 `0x1c` |
| Ctrl+] | 发送 `0x1d` |
| Ctrl+^ 或 Ctrl+6 | 发送 `0x1e` |
| Ctrl+_ 或 Ctrl+- | 发送 `0x1f` |
| Ctrl+? | 发送 DEL，`0x7f` |
| Enter | 发送换行 |
| Backspace | 发送 DEL 删除字符 |
| Esc、Tab | 向程序传递 Escape 或 Tab |
| 方向键、Home、End、PageUp、PageDown、Insert、Delete、F1–F12 | 转换为终端转义序列并传递给终端内程序 |

Ctrl+C 保留终端控制字符的含义。PTY 默认设置下，Ctrl+C 发送 `SIGINT`，Ctrl+\ 发送 `SIGQUIT`，
Ctrl+Z 发送 `SIGTSTP`；默认规范输入模式下，Ctrl+D 表示输入结束，Ctrl+U 清除尚未提交的当前行。
交互式 Shell 或其他程序可以修改终端模式，因此编辑、补全、历史和清屏等操作以运行中的程序为准。

实现：[Busyterm 输入](../user/busyterm.rs)、[剪贴板路由](../graphics/clipboard.cpp)、
[PTY 行规程](../OpenXJ380/driver/fs/vfs/pty.cpp)。

### SpaceTerminal

| 按键 | 功能 |
| --- | --- |
| Enter | 执行命令；命令行程序等待输入时提交当前输入行 |
| Backspace | 删除当前输入末尾字符 |

SpaceTerminal 是 `user/shell` 实现的原生终端，与 Busyterm 的 PTY 和剪贴板按键支持范围不同。
其内置 `edit` 编辑器通过输入 `w`、`q`、`h` 等命令保存、退出和查看帮助。

实现：[SpaceTerminal 消息处理](../user/shell/shell_main.cpp)、[内置命令编辑器](../user/shell/shell_editor.cpp)。

## 浏览器

| 快捷键或按键 | 功能 | 适用范围 |
| --- | --- | --- |
| Ctrl+L | 聚焦并全选地址栏 | 浏览器窗口 |
| Ctrl+F | 打开并聚焦页内查找 | 有可查找内容时 |
| Alt+←／→ | 后退／前进 | 有对应历史记录时 |
| F5 | 重新加载 | 当前页面 |
| F3 | 查找下一个匹配项；查找栏未打开时先打开 | 页内查找 |
| Shift+F3 | 查找上一个匹配项 | 页内查找 |
| Enter | 转到输入的网址 | 地址栏；启动保护期间的残留 Enter 可能被忽略 |
| Enter | 查找下一个匹配项 | 查找栏 |
| Esc | 按优先级关闭弹出菜单、关闭查找栏或停止加载 | 浏览器窗口 |
| Tab／Shift+Tab | 正向／反向切换网页表单焦点 | 页面表单 |
| Enter | 提交表单或激活当前控件；多行文本框插入换行 | 页面表单 |
| Space | 激活当前非文本表单控件 | 页面表单 |
| ←／→、Home／End | 移动文本光标 | 地址栏、查找栏或可编辑网页表单 |
| Shift+←／→、Shift+Home／End | 扩展文本选区 | 地址栏、查找栏或可编辑网页表单 |
| Ctrl+A／C／X／V | 全选／复制／剪切／粘贴文本 | 地址栏、查找栏或可编辑网页表单；密码框禁止复制和剪切 |
| Backspace | 删除选区或光标前的字符 | 当前可编辑输入区域 |
| Delete | 删除选区或光标后的字符 | 可编辑网页表单 |

网页脚本可以处理表单中的部分按键。页面正文的文本选择与输入框编辑是不同功能。

实现：[浏览器键盘事件](../user/browser/browser_app.cpp)。

## 文件管理器与文件对话框

| 界面 | 快捷键或按键 | 功能 |
| --- | --- | --- |
| 文件管理器 | Ctrl+C 或 Ctrl+Insert | 复制选中的文件或目录 |
| 文件管理器 | Ctrl+X 或 Shift+Delete | 剪切选中的文件或目录 |
| 文件管理器 | Ctrl+V 或 Shift+Insert | 粘贴到当前目录 |
| 文件管理器 | F5 | 刷新，重新读取偏好和语言，取消正在进行的行内重命名 |
| 文件管理器 | Enter | 完成正在进行的行内重命名 |
| 打开／保存文件对话框 | Enter | 确认当前选择或保存文件名 |
| 保存文件对话框 | Backspace | 删除文件名末尾字符 |

文件管理器当前选择单个项目，粘贴文件列表也只接受单个项目。
Shift+Delete 在这里表示剪切；删除文件使用界面中的删除操作。
文件对话框的取消操作使用“取消”按钮。

实现：[文件管理器](../user/fmanager/fmanager.cpp)、[文件对话框](../user/filedlg/filedlg.cpp)。

## Texter 文本编辑器

| 快捷键或按键 | 功能 |
| --- | --- |
| Ctrl+A | 全选文档 |
| Ctrl+C／X／V | 复制／剪切／粘贴 |
| Ctrl+Insert、Shift+Insert、Shift+Delete | 分别复制、粘贴、剪切 |
| ←／→ | 按字符移动光标 |
| ↑／↓ | 移到上一行／下一行 |
| Home／End | 移到当前行开头／末尾 |
| Shift+方向键 | 扩展选区 |
| Shift+Home／End | 扩展选区到当前行开头／末尾 |
| PageUp／PageDown | 按可见行数向上／向下滚动 |
| Backspace／Delete | 删除选区或光标前／后的字符 |
| Enter | 插入换行 |

新建、打开、保存、另存为通过工具栏按钮操作。

实现：[Texter](../user/texter/texter.cpp)。

## 图片查看器 Picturer

| 快捷键或按键 | 功能 |
| --- | --- |
| Ctrl+O | 打开图片 |
| ←／→ | 上一张／下一张图片 |
| + 或 = | 放大 |
| - 或 _ | 缩小 |
| 0，也支持 Ctrl+0 | 适应窗口 |
| 1，也支持 Ctrl+1 | 按实际像素显示 |
| Esc | 取消拖动并恢复适应窗口 |

滚轮缩放；按住鼠标左键拖动平移图片；双击画布切换适应窗口与实际像素。

实现：[Picturer](../user/picturer/picturer.cpp)。完整说明见 [图片查看器文档](PICTURE_VIEWER.md)。

## 图库 Gallery

### 列表和相册

| 快捷键或按键 | 功能 |
| --- | --- |
| Ctrl+F | 聚焦搜索 |
| Ctrl+A | 全选当前列表中的项目；搜索框已有焦点时标记其文本供整体替换 |
| Ctrl+单击 | 切换项目选中状态并进入多选 |
| F2 | 重命名所选项目 |
| Delete | 请求删除所选项目，随后通过确认按钮执行 |
| F5 | 刷新图库 |
| PageUp／PageDown | 向上／向下滚动一页 |
| Esc | 退出多选并清除选择；搜索框中则清空搜索并退出搜索焦点 |
| Enter | 搜索框中立即更新搜索结果 |

### 查看和编辑图片

| 快捷键或按键 | 功能 |
| --- | --- |
| ←／→ | 上一张／下一张图片 |
| + 或 =／- | 放大／缩小 |
| 0／1 | 适应窗口／实际像素 |
| Ctrl+Z／Ctrl+Y | 撤销／重做图像编辑 |
| Ctrl+S | 保存为新的 PNG 副本，保留原图 |
| F5 | 刷新图库 |
| Esc | 先取消裁剪框；没有裁剪框时返回列表 |

图库的输入对话框中，Enter 确认文字输入，Esc 取消，Backspace 删除，Ctrl+A 标记已有文字供整体替换。
删除等确认对话框使用明确的按钮点击确认。

实现：[Gallery](../user/gallery/app.cpp)。完整说明见 [图库文档](GALLERY.md)。

## xPhoton 绘图工具

### 文件和编辑

| 快捷键或按键 | 功能 |
| --- | --- |
| Ctrl+N／Ctrl+O／Ctrl+S | 新建／打开／保存 |
| Ctrl+Shift+S | 另存为 |
| Ctrl+Z | 撤销 |
| Ctrl+Y 或 Ctrl+Shift+Z | 重做 |
| Ctrl+A | 全选画布 |
| Ctrl+C／X／V | 复制／剪切／粘贴图像选区 |
| Ctrl+Insert、Shift+Insert、Shift+Delete | 分别复制、粘贴、剪切图像选区 |
| Delete | 删除图像选区 |
| Esc | 取消当前手势；没有手势时关闭菜单并清除选区 |
| F1 | 打开“关于与快捷键” |

### 工具与颜色

以下字母键在普通画布操作时使用，输入对话框中按该对话框的规则处理。

| 按键 | 工具或动作 |
| --- | --- |
| P | 铅笔 |
| B | 画笔 |
| E | 橡皮擦 |
| F | 填充 |
| I | 吸管 |
| L | 直线 |
| R | 矩形 |
| O | 椭圆 |
| S | 选区 |
| H | 平移 |
| X | 交换前景色与背景色 |
| [／] | 减小／增大画笔尺寸 |

### 视图与组合操作

| 快捷键或操作 | 功能 |
| --- | --- |
| Ctrl++ 或 Ctrl+= | 放大 |
| Ctrl+- | 缩小 |
| Ctrl+0 | 适应窗口 |
| Ctrl+滚轮 | 缩放 |
| 滚轮／Shift+滚轮 | 垂直／水平滚动画布 |
| 方向键 | 每次沿对应方向滚动画布 32 像素 |
| Space+拖动或鼠标中键拖动 | 临时平移画布 |
| Shift+绘制直线 | 约束为水平、垂直或对角线 |
| Shift+绘制矩形／椭圆 | 约束为正方形／圆 |

### 对话框

| 场景 | 按键 | 功能 |
| --- | --- | --- |
| 数值／颜色对话框 | Enter／Esc | 确认／取消 |
| 双字段数值对话框 | Tab | 切换字段并标记原值供替换 |
| 数值／颜色对话框 | Backspace | 删除当前字段的字符或待替换内容 |
| 未保存修改提示 | S 或 Enter | 保存 |
| 未保存修改提示 | D | 放弃修改并继续待执行操作 |
| 未保存修改提示 | Esc | 取消待执行操作 |
| 覆盖文件提示 | S 或 Enter | 确认覆盖 |
| 覆盖文件提示 | Esc | 取消覆盖 |

实现：[xPhoton 按键及鼠标处理](../user/xphoton/app.cpp)。完整说明见 [xPhoton 文档](../user/xphoton/README.md)。

## 压缩管理器 xArchive

| 快捷键或按键 | 功能 |
| --- | --- |
| Ctrl+O | 打开归档文件 |
| Ctrl+A | 全选当前列表 |
| Ctrl+单击 | 添加或取消单项选择 |
| Shift+单击或 Shift+↑／↓ | 选择连续范围 |
| ↑／↓ | 选择上一项／下一项 |
| Enter | 打开所选目录或归档，或激活所选项目 |
| Backspace | 返回上一级目录或归档路径 |
| F5 | 刷新 |
| F1 | 帮助 |
| Esc | 普通界面关闭应用；对话框中取消 |
| Enter | 对话框中确认 |

实现：[xArchive](../user/xarchive/xarchive.cpp)。完整说明见 [压缩管理器文档](XARCHIVE.md)。

## 截图工具

| 快捷键或操作 | 功能 |
| --- | --- |
| Win+Shift+S | 启动截图选择界面 |
| 鼠标拖出矩形并松开 | 截取选定区域 |
| Enter | 截取整个屏幕 |
| Esc | 取消截图并退出 |

截图会复制图像到系统剪贴板，并以 BMP 保存到当前用户桌面。

实现：[截图工具](../user/snippingtool/snippingtool.cpp)。保存位置和接口说明见 [截图文档](SCREEN_CAPTURE.md)。

## 日历与计算器

| 应用 | 按键 | 功能 |
| --- | --- | --- |
| 日历 | ← 或 PageUp | 上一个月 |
| 日历 | → 或 PageDown | 下一个月 |
| 日历 | ↑ | 下一年 |
| 日历 | ↓ | 上一年 |
| 日历 | Home | 回到今天所在月份并选中今天 |
| 日历 | Esc | 关闭日历 |
| 计算器 | 0–9 | 输入数字 |
| 计算器 | +、-、*、/ | 加、减、乘、除 |
| 计算器 | = 或 Enter | 计算当前表达式 |
| 计算器 | Backspace | 删除末位数字 |

实现：[日历](../user/calendar/calendar.cpp)、[计算器](../user/calc/calc.rs)。

## 登录与账户密码

| 界面 | 按键 | 功能 |
| --- | --- | --- |
| 首次创建账户 | Tab | 在用户名、密码、确认密码三个字段间循环切换 |
| 首次创建账户 | Enter | 提交账户创建 |
| 登录 | Enter | 提交登录 |
| 首次创建账户／登录 | Backspace | 删除当前字段末尾字符 |
| 控制中心修改密码 | Tab | 在新密码与确认密码字段间切换；当前密码步骤保持当前字段 |
| 控制中心修改密码 | Enter | 提交当前验证或修改步骤 |
| 控制中心修改密码 | Esc | 关闭密码对话框 |
| 控制中心修改密码 | Backspace | 删除当前字段末尾字符 |
| 关机／重启确认框 | Enter／Esc | 确认／取消 |

实现：[登录](../user/login/login.cpp)、[密码修改](../user/ctrlmenu/cm_account.cpp)、
[电源操作确认](../special/xtui.cpp)。

## 原生安装器

主分区固定使用 ext4，独立的 UEFI 引导分区使用 FAT32。

| 按键 | 功能 | 场景 |
| --- | --- | --- |
| F2 | 切换中文／英文 | 安装器界面 |
| F5 | 重新检测目标磁盘 | 首页 |
| ↑／↓ | 选择上一个／下一个目标磁盘 | 首页 |
| Enter | 进入安装确认页 | 首页，满足确认条件时 |
| Esc | 返回首页 | 安装确认页 |
| F8 | 提交安装 | 安装确认页，满足安装条件时 |
| F12 | 关机 | 安装成功后 |

窗口过小时只处理语言切换；其余按键需界面满足正常显示尺寸。

实现：[原生安装器](../user/installer/installer.cpp)。

## UEFI 启动菜单

| 按键 | 功能 | 场景 |
| --- | --- | --- |
| Delete | 进入高级启动菜单 | 开机提示期间 |
| Enter 或 Esc | 跳过菜单，正常启动 | 开机提示期间 |
| ↑／↓ | 循环选择启动项 | 高级启动菜单 |
| Enter | 立即启动所选项 | 高级启动菜单 |
| Esc | 正常启动 | 高级启动菜单 |
| 1–9 | 直接选择并立即启动相应项 | 高级启动菜单 |

数字对应当前菜单中的名称：

| 数字 | 启动菜单项 |
| --- | --- |
| 1 | Safe Mode，安全模式 |
| 2 | Safe Mode with Networking，带网络的安全模式 |
| 3 | Safe Mode with Command Prompt，带命令提示符的安全模式 |
| 4 | Enable Boot Logging，启用启动日志 |
| 5 | Show Boot Progress，显示启动进度 |
| 6 | Enable low-resolution video，低分辨率视频 |
| 7 | Last Known Good Configuration，最近一次正确配置 |
| 8 | Disable loadable kernel modules，禁用可加载内核模块 |
| 9 | Start XJ380 Normally，正常启动 |

菜单 1–3 当前设置相同的安全启动标志。

实现：[UEFI 启动菜单](../boot/bootx64.c)。

## 其他工具与演示

| 应用 | 按键 | 功能 |
| --- | --- | --- |
| Chat | Enter／Backspace | 发送消息／删除输入末尾字符 |
| Netcfg | Enter／Backspace | 执行网络配置命令／删除输入末尾字符 |
| Httpget | Enter／Backspace | 提交 HTTP 请求／删除输入末尾字符；启动保护期间的 Enter 会被忽略 |
| Highlight Demo | A／B／C／D／E | 分别发送重点、提醒、告警、警告、成功通知；C、D 需要 Root／System |
| Highlight Demo | Q | 退出 |
| Animation Demo | M | 触发窗口移动动画 |
| C 兼容层演示 | 任意键 | 结束演示 |
| CP537 | Enter | 等待结束提示时退出演示 |

仓库保留的 XML Viewer 源码另有：输入区未聚焦时 W／S 向上／向下滚动，Enter 解析输入，
输入区中 Backspace 删除字符。当前根 Ninja 应用清单不构建此工具。

实现：[Chat](../user/chat.cpp)、[Netcfg](../user/netcfg.cpp)、[Httpget](../user/httpget.cpp)、
[Highlight Demo](../user/highlight_demo.cpp)、[Animation Demo](../user/animation_demo.cpp)、
[C 兼容层演示](../user/ccompat_demo.c)、[CP537](../user/cp537.cpp)、[XML Viewer](../user/xmlviewer.cpp)。
