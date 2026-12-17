# G06 浏览器国际化适配

状态：编译、链接通过。未执行功能测试，待主会话统一验收。

浏览器第一方窗口、工具栏、菜单、状态、错误页、连接信息、回退 HTML 包装、表单默认按钮和表单提交错误接入稳定 key。表单模型原始错误保留，在界面展示边界转换；网络错误按完整语言 ID 查找。现有语言偏好读取和子模块原有修改保留。

实际修改的浏览器子模块文件：`browser_app.cpp`、`browser_fetch.h`、`browser_form_controls.h`、`browser_language.h`（新增）、`browser_js.h`、`browser_js.cpp`、`browser_scripting.h`。父仓库资源为 `translations/zh_CN/browser.json`、`translations/en_US/browser.json`、`translations/zh_MS/browser.json`；另有本报告。未切换分支或提交。

共 105 个 `browser.*` key；三份资源 key 集合相同，zh_MS 的新增值复制 zh_CN。原本只有英文的待补译 key：`browser.form.reset`、`browser.form.submit`、`browser.form.error.no_enabled_form`、`browser.form.error.detached`、`browser.form.error.submit_disabled`、`browser.form.error.get_only`、`browser.form.error.invalid_action`、`browser.form.error.url_limit`。四种新增语言未填伪译文。

语言映射：目录查找保留 ID 2 的 zh_MS 独立身份；网页和内部 HTML 的标准语言标记分别为 zh_CN→`zh-CN`、en_US→`en-US`、zh_MS→`zh-CN`、zh_TW→`zh-TW`、ja_JP→`ja-JP`、fr→`fr`、de→`de`。`navigator.language` 为上述标记；`navigator.languages` 对有地区的标记依次包含完整标记和主语言，对 fr/de 仅包含该标记。litehtml 语言/地区按同一映射，fr/de 地区为空。语言在浏览器启动读取，重开后生效。

剩余硬编码分类：网页正文、页面标题、URL、表单用户数据、HTTP 状态及协议字段、JS API 属性和异常消息属于网站数据或协议，保留；JavaScript 引擎、资源加载及图片解码的串口诊断、解码内部错误保留原文，非界面文案；`errno`、`TLS` 和数字是错误详情中的技术标识。QuickJS bootstrap 的中文默认值为宿主未提供语言时的默认值，页面脚本执行前由宿主覆盖。内部 HTML 包装的 CSS、编码和标签为机器语法。

主会话注意：`browser_fetch_error_message` 的第三参数现为完整语言 ID，旧宿主探针 `tests/browser_runtime_probe.cpp` 仍按英文布尔值调用，应在统一验收时改用实际语言 ID 并保证宿主链接提供 `xapi_Translate`。现有表单原文映射依赖模型错误原文，后续改动模型错误时需同步更新显示映射。七语言视觉布局、语言声明和网络/表单行为等待统一验收。

编译与链接：在 `/tmp/xj380-i18n-build.lock` 持锁进程中发布三份片段，依次执行 `./ninja -f build.ninja i18n` 和 `./ninja -f build.ninja out/browser.elf -j4`，均退出 0；日志 `/tmp/xj380-i18n-G06-build-fixed.log`。首次预检刷新构建图并要求重跑（退出 1，日志 `/tmp/xj380-i18n-G06-build.log`）；后一次编译发现 hosted include 路径缺少 XAPI 头文件（退出 1，日志 `/tmp/xj380-i18n-G06-build-final.log`），已改用现有相对头文件路径并完成上述重编译。`browser_start.cpp` 有已有的 extern 初始化警告。没有其他 G06 目标未覆盖。

## 主会话整合更新

xMuon（`user/browser`）资源已按用户要求移至 `user/browser/translations/<locale>.json`；父仓库不保留副本。
