# 多语言适配统一验收

本文保留框架适配阶段的验收记录。后续翻译完成情况及界面修复见
[翻译统一验收](../i18n-translation-status/integration.md)。

日期：2026-11-13。验收范围为框架、应用接入和现有文案回退；新增翻译仍留到最后。

状态：适配阶段统一验收通过。公共缺口已补齐，新增语言的实际译文等待下一阶段。

## 主会话补齐的项目

- 新增无文件访问、无分配、无权限申请的 `xapi_GetLanguage()` 和原生
  `ui_language_snapshot()`。登录迁移准备语言，认证就绪后可见；未就绪阶段回退 0。
  控制中心仅在获准且保存成功后重载和发布，拒绝、取消和失败均保持原值。
- 接入原生快捷栏、电源菜单、窗口菜单和窗口切换提示；截图和设置修改安全通知使用
  显示会话语言，保留通知去重身份和授权策略。偏好重载使用可阻塞文件操作的 IRQ 边界。
- 补齐权限演示、C 演示、独立动态链接器帮助及三个 StardustUI 示例。权限演示的界面文案
  与串口/导出协议分开；StardustUI 只在产品示例边界启用 XAPI，其他平台保留原文。
- 旧安装服务的显示语言改为会话快照，目标系统语言继续取原请求；没有扩展写入模式或协议。
  原生安装器的界面语言与安装包目标语言继续分离，安装安全确认和任务状态机保持原义。
- 目录生成结果兼容 C/C++，产品静态和动态 XAPI 都提供翻译和会话语言接口；补齐原生
  编译单元、独立 C 示例和动态 XAPI 对生成目录的显式依赖。
- 等宽字体缺少的繁体、假名和西文重音字形使用现有可信 UI 字体；保留单/双列步进，
  组合符维持零步进，绘制/测量/光标定位采用相同规则，未替换既有字体资产。
- 更新宿主适配器以使用实际资源与查找实现，保留登录、权限、拒绝写入、缓存与事件顺序断言。
  浏览器运行时探针改为传完整语言 ID。

## 独立仓库资源

按用户要求，xPhoton 和 xMuon 的文案随各自仓库维护，父仓库不保留重复副本。

| 资源目录 | zh_CN / en_US / zh_MS 各语言 key 数 |
| --- | ---: |
| `translations/`（系统与其余应用） | 1577 |
| `user/xphoton/translations/` | 106 |
| `user/browser/translations/`（xMuon） | 105 |
| 合计 | 1788 |

三种基础语言的 key 集一致。已有 9 个 Dock 的 zh_MS 自定义值保持原样，其余新增 zh_MS
条目复制中文。zh_TW、ja_JP、fr、de 保留空资源文件并使用已有文案回退，没有填写新增译文。
只有一种原文的条目仍保留原文，待补译清单见各组报告。

系统生成器合并三个资源根，检查跨仓库重复 key、基础语言集合和格式参数；Ninja 跟踪
这些文件及新增片段。独立目录可单独传给 `--directory`，无需父仓库副本。

七个持久化 ID 与顺序保持不变；zh_TW 的显示名统一为 **繁體中文（中國台灣）**。
`zh_TW` / `zh-TW` 技术标识继续兼容。

## 构建与宿主回归

- 在独立源码副本、空 `out/` 和独立 Ninja 状态下完成 810 步 `all` 全量构建；没有清理共享
  工作区。最后的显示名与会话快照调整继续在该副本重编译。
  日志：`/tmp/xj380-i18n-integration-clean-build-retry.log`。
  最终副本构建与静态/动态 API 导出验证：`/tmp/xj380-i18n-integration-shared-export.log`。
  `libxapi.so.1` 已核对导出 `xapi_Translate`、`xapi_GetLanguage` 和 `xapi_SetDropDownItems`。
- 没有现成 Ninja 目标的 XML Viewer 另以当前工具链和最终 XAPI 完成独立编译、链接；
  产物：`/tmp/xj380-i18n-acceptance/xmlviewer.elf`。
- 主要宿主回归：101 项中 100 项通过，1 项为默认关闭的 4 GiB 归档长测。
  覆盖下拉框、原子绘制、登录/OOBE、文件管理、归档、媒体、截图安全、权限、拒绝保存、
  设置迁移、输入、共享 XAPI 与文字布局。
  日志：`/tmp/xj380-i18n-integration-host-final.log`。
- 浏览器应用、原生 HTTP 适配和重试策略 4 项通过；实际导航/DOM/表单路径使用宿主实现和
  脚本传输。日志：`/tmp/xj380-i18n-integration-browser.log`。
- 资源归属、构建图、字体/输入定位等后续 40 项检查通过；真实字体覆盖 192 种配置，另验证
  7 个缺字回退的实际位图与光标位置。
  日志：`/tmp/xj380-i18n-integration-final-checks.log`。
- 会话中途关闭、C 查找、登录设置迁移等 19 项通过；最终地区显示名与目录检查另记录在
  `/tmp/xj380-i18n-integration-latest.log`。
  动态控件辅助函数及资源依赖补充检查 46 项通过：`/tmp/xj380-i18n-integration-api-final.log`。

## QEMU 验证

均使用自有临时 FAT32 镜像、4 CPU TCG 和实际构建的应用。功能检查未写入实际安装盘。

- 下拉框：鼠标选项、外部取消、Esc、七语言键盘选择、拒绝保存、批准后发布和账户隔离通过。
  选择 de 后仅 audituser 为 6，Root 保持 0。观察器只加入临时图形模块，转发给原处理函数。
  首轮结果：`/tmp/xj380-i18n-acceptance/dropdown-final/verification.json`。
  最终显示名后的复验输出：`/tmp/xj380-i18n-acceptance/dropdown-accepted/`。
- 未替换登录界面、未修改 ready 状态的普通 GUI 回归通过：首次建户、第二次开机密码登录、
  桌面/Dock、连续启动 15 个文件管理器，以及控制中心系统/外观/应用页面。
  结果：`/tmp/xj380-i18n-acceptance/gui/verification.json`。
- 16 个代表性应用的 fr 缺译回退、普通启动、窗口检查和截图通过，覆盖计算器、日历、
  闹钟、任务管理器、编辑器、Shell、归档、Gallery、查看器、xPhoton、xMuon、权限演示、
  三个 StardustUI 示例与安装器无会话页面。
  结果：`/tmp/xj380-i18n-acceptance/apps-accepted/verification.json`。
- xPhoton 与 xMuon 另经普通标题栏拖动检查可见界面文案，补查工具栏、菜单和状态内容，
  两项通过：`/tmp/xj380-i18n-acceptance/independent-app-layout/verification.json`。

应用批量检查先等待真实桌面/Dock 就绪；握手结果由探针在自己的目录同步写入，避免启动
期间 UART 丢记录造成误判。测试代码不添加应用实例数或启动频率限制，不改变生产启动路径。

## 后续翻译范围

本轮检查现有中英文、zh_MS 自定义内容和缺译回退。新译文填入后仍需检查完整性与文字长度，
届时再执行 `--strict`。日期与数字沿用现有显示格式和资源入口，未引入完整区域格式库。
QEMU 使用 PS/2、无网卡环境；没有将离线浏览器界面和宿主网络协议检查宣称为真实联网验收。
