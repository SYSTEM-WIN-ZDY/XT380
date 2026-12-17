# G07 安装器与原生系统界面

状态：指定目标编译、链接通过；部分文案等待共享能力。**未执行功能测试，待主会话统一验收**。

## 已适配

- `user/installer/installer.cpp`：页面、进度、错误和确认文本改为 `installer.*` 稳定标识。界面初始语言读取当前用户偏好；F2 和原有语言按钮可选择界面语言，使用全部七个固定 ID。请求模型仍使用安装包目标语言，不增加目标语言、分区或安装模式能力。输入队列、确认路径和磁盘操作未改动。
- `graphics/permissions.cpp`：权限类别、能力、审批文字和带参数的说明改为 `permissions.*`；继续在原有锁外读取审批会话用户的语言，授权策略与点击处理不变。
- `special/xinstaller.cpp`：旧安装器服务中的预检、进度、日志、救援信息和带参数详情改为 `native_installer.*`；未改变旧协议、写入策略或其目标语言处理。旧接口仍以同一个协议语言参数决定自身显示及目标设置，需要共享协议设计才能分离；现行原生安装器没有调用其写入路径。
- 子模块：未修改。

资源：`translations/{zh_CN,en_US,zh_MS}/{installer,native_installer,permissions}.json`。各前缀分别为 73、131、30 个 key；三种语言 key 集一致，`zh_MS` 新项复制 `zh_CN`，没有仅一种原文而待补译的新增 key。未新增其他四种语言的译文。

## 尚未迁移和分类

- `graphics/desktop.cpp` 的快捷栏“文件、设置、终端、进程、关于”和电源菜单“重启、关机、刷新”；`driver/ps2/mouse.cpp` 的窗口菜单“还原、最小化、最大化、关闭”；`graphics/window/windowm.cpp` 的窗口切换标题及无标题窗口默认名：均为用户可见文本，等待安全的会话语言快照接口及布局验收。快捷栏固定宽度和命中区域需要一起评估，不能只扩宽文字并改变命中含义。
- `kernel/screen_capture_notice.cpp` 和 `kernel/settings_change_notice.cpp` 的应用默认名及截图、设置修改安全通知：用户可见，等待安全的会话语言快照接口。通知去重键及锁边界必须保持；不能以触发进程的语言代替当前审批/显示会话语言。
- `special/xinstaller.cpp` 的初始静态进度“等待安装”和“请选择目标硬盘，然后开始安装。”仍为中文；它在任何请求之前初始化，需定义初始化显示语言与读取时机后迁移。
- `graphics/toast.cpp`、`graphics/highlight.cpp`、`kernel/highlight_notice.cpp` 的显示正文来自调用方或队列，没有发现属于这些文件自身的固定用户文案；保留用户内容。路径、文件系统名、磁盘名、程序名、数字单位、PID/PPID/TID、诊断日志和协议字段保持原义。
- 安装器仍使用原有手绘按钮，不使用 XPaint 下拉控件；迁移下拉需要处理原有渲染事务和事件队列、旧帧点击丢弃与安全确认交互，应由主会话统一设计和验收。中文和 English 按钮保留直选行为，F2 轮换七语言；不涉及目标语言。

## 需主会话处理

- `graphics/permissions.cpp` 和 `special/xinstaller.cpp` 新包含 `<user/i18n.h>`，各自的原生对象必须显式依赖 `out/i18n/catalog.h`，由主会话修改共享 Ninja 生成规则并验证干净构建。本组没有修改共享构建规则。
- 提供无文件访问、无解析、可在输入和通知相关上下文安全读取的当前显示会话语言快照，并定义登录、语言设置变更、注销及图形重绘时的发布和刷新语义；再完成上述原生菜单和安全通知。不要在自旋锁内读取用户文件或解析 JSON。
- 旧安装服务的 `language` 同时用于文案和目标设置，需共享协议层面独立表示显示语言与目标语言；本组未扩展协议或安装能力。

## 编译

- 持 `/tmp/xj380-i18n-build.lock` 发布三语言片段后执行 `./ninja -f build.ninja i18n`：首次退出 1，预检提示已刷新 `build.ninja`、要求重跑。日志：`/tmp/xj380-i18n-G07-build.log`。
- 在同一持锁进程中重跑 `./ninja -f build.ninja i18n`，随后运行 `./ninja -f build.ninja out/installer.elf out/graphics.sys out/kernel.krl -j4`，两步均退出 0；日志：`/tmp/xj380-i18n-G07-rebuild.log`。
- 恢复原有语言按钮的直选语义后，以相同持锁命令再次执行目录生成及三个目标的编译和链接，均退出 0；日志：`/tmp/xj380-i18n-G07-final-build.log`。两个链接器分别提示现有 `hankaku.o` 和 `xj380_2.o` 缺少 `.note.GNU-stack`；未修改这些对象。
- 资源静态检查确认三语言 key 集和格式参数一致；`git diff --check` 对本组三个源码文件通过。没有运行宿主行为测试、应用、QEMU、截图、镜像或安装流程。

## 主会话整合更新

主会话已提供 `<user/ui_language.h>` 的无文件访问语言快照，补齐原生菜单与安全通知，并添加生成目录显式依赖。旧安装服务显示文字改用会话语言，目标语言保留原协议字段；初始进度也已接入资源。详见 integration.md。
