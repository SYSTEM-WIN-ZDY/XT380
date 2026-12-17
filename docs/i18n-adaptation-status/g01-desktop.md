# G01：桌面、账户入口与控制中心

状态：编译、链接通过。**未执行功能测试，待主会话统一验收**。

## 适配范围

- 登录及首次建户、账户密码弹窗、桌面小组件和菜单、Dock、控制中心配置页与动态文案、应用陈列柜、启动器显示均使用带上下文的资源键。桌面日期、控制中心日期和星期提供可翻译的格式或名称入口。
- 启动器搜索当前语言的应用名称和说明，同时保留原有中文、英文、路径和关键词搜索。控制中心七语言下拉框的选项、取消和保存路径保持原样；配置中的 `@` 动态值和 action 保持原样。
- `init` 只有串口自检诊断输出，没有新增界面资源。
- 实际修改：`user/login/login.cpp`、`user/desktop/desktop.cpp`、`user/dock/dock.cpp`、`user/ctrlmenu/cm_account.cpp`、`cm_appearance.h`、`cm_graph.cpp`、`cm_settings.cpp`、`ctrlmenu.cpp`、`user/launcher/launcher.rs`、`resources/ctrlmenu.settings`。未修改子模块。
- 新增资源片段：`translations/{zh_CN,en_US,zh_MS}/{login,desktop,dock,ctrlmenu,launcher}.json`。

## 资源及保留内容

| 前缀 | key 数量（每语言） |
| --- | ---: |
| init | 0 |
| login | 24 |
| desktop | 21 |
| dock | 9 |
| ctrlmenu | 224 |
| launcher | 46 |

各片段的 `zh_CN` / `en_US` key 集合一致，新增 `zh_MS` 全部复制中文；未添加其他四种语言的译文。仅有相同原文的 `ctrlmenu.config_network.dns`（协议缩写 DNS）和 `ctrlmenu.showcase_title.nut`（产品名 Nut），均无待补译文本。其余片段保留已有中英文；日期格式的占位符统一为相同类型，显示的数字格式保持原意。

启动器原有闹钟说明的中文搜索别名含无效 UTF-8 字节；为使目录满足 UTF-8 要求，资源中的对应文字修复为“闹钟、重复设置与秒表”，原搜索别名字节保留。请主会话验收该显示与搜索行为。

剩余硬编码按用途保留：

- `init` 串口自检日志为诊断输出，非界面文案。
- 启动器原始双语名称及说明和拼音关键词为搜索别名；控制中心、桌面和 Dock 数据表保留原双语数据，其中控制中心无路径条目还以原中文名作为启动去重标识；实际显示使用资源键。
- 文件路径、文件名、用户输入、动态网络数据、IME 注册名称、应用与协议名称、权限代码、单位、键盘布局、时间偏移和分辨率等为数据或标识；启动器中的路径说明不进入翻译目录。控制中心继续兼容外部配置的 `中文^English` 写法。
- 七种语言的原生名称是下拉框选项；保持原有顺序、文本和持久化编号。布局、语言切换、回退及长译文显示仍需统一验收。

## 编译与链接

在 `/tmp/xj380-i18n-build.lock` 的同一持锁进程内发布三语言片段并运行：

```sh
./ninja -f build.ninja i18n
./ninja -f build.ninja out/init.elf out/login.elf out/desktop.elf out/dock.elf out/ctrlmenu.elf out/launcher.elf -j4
```

第一次 `i18n` 预检退出非零，明确提示已刷新构建图并要求重跑，日志为 `/tmp/xj380-i18n-G01-i18n.log`。重新持锁发布后，`i18n` 和六个目标的编译、链接均退出 0；日志分别为 `/tmp/xj380-i18n-G01-i18n-retry.log` 和 `/tmp/xj380-i18n-G01-build.log`。`desktop.cpp` 有既有 `poll_desktop_settings` 未使用警告。`git diff --check` 未发现空白错误。

没有运行应用、宿主行为测试、QEMU、截图或镜像制作。未新增 `<user/i18n.h>` 原生编译单元，未修改公共接口或构建规则；本组没有发现必须由主会话补充的共享接口或构建依赖。最终七语言翻译、干净构建与功能验收由主会话处理。
