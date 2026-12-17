# 德语翻译状态

已覆盖全部当前基础资源；语言代码为 `de`。xPhoton 和 xMuon 的资源保留在各自仓库。

## 覆盖与文件

| 资源 / 应用 | 条目 |
| --- | ---: |
| `translations/de.json` | 3 |
| `translations/de/alarmclock.json` | 62 |
| `translations/de/animation_demo.json` | 4 |
| `translations/de/bcms_sp.json` | 2 |
| `translations/de/busyterm.json` | 8 |
| `translations/de/calc.json` | 2 |
| `translations/de/calendar.json` | 28 |
| `translations/de/ccompat_demo.json` | 5 |
| `translations/de/chat.json` | 27 |
| `translations/de/cp537.json` | 2 |
| `translations/de/ctrlmenu.json` | 224 |
| `translations/de/desktop.json` | 21 |
| `translations/de/dock.json` | 9 |
| `translations/de/elfrun.json` | 8 |
| `translations/de/filedlg.json` | 14 |
| `translations/de/fmanager.json` | 100 |
| `translations/de/gallery.json` | 91 |
| `translations/de/highlight_demo.json` | 10 |
| `translations/de/httpget.json` | 59 |
| `translations/de/installer.json` | 73 |
| `translations/de/launcher.json` | 46 |
| `translations/de/login.json` | 24 |
| `translations/de/msgtest.json` | 26 |
| `translations/de/native_installer.json` | 133 |
| `translations/de/netcfg.json` | 47 |
| `translations/de/nut.json` | 33 |
| `translations/de/permission_demo.json` | 51 |
| `translations/de/permissions.json` | 30 |
| `translations/de/picturer.json` | 23 |
| `translations/de/pinyin_settings.json` | 29 |
| `translations/de/pinyin_ui.json` | 1 |
| `translations/de/rtld_demo.json` | 1 |
| `translations/de/shell.json` | 89 |
| `translations/de/snippingtool.json` | 5 |
| `translations/de/stardust_duckchat.json` | 31 |
| `translations/de/stardust_helloworld.json` | 6 |
| `translations/de/stardust_layout.json` | 1 |
| `translations/de/system_notices.json` | 3 |
| `translations/de/system_ui.json` | 14 |
| `translations/de/taskmgr.json` | 46 |
| `translations/de/texter.json` | 26 |
| `translations/de/xarchive.json` | 143 |
| `translations/de/xjver.json` | 8 |
| `translations/de/xmlviewer.json` | 9 |
| `user/xphoton/translations/de.json` | 106 |
| `user/browser/translations/de.json` | 105 |
| 系统及其他应用合计 | 1577 |
| xPhoton | 106 |
| xMuon | 105 |
| **总计** | **1788** |

## 静态校验

- `python3 /tmp/xj380-i18n-translate-de-all/check.py`：三资源根的 key 集、重复 key、跨根重复、非空字符串、NUL、printf 签名、换行及首尾空白通过；逐文件和各根数量见该脚本输出。
- 逐文件对比 `zh_CN` 与 `en_US` key 集一致；静态检查只读取基础语言和 de。
- `python3 tools/gen_i18n.py --directory /tmp/xj380-i18n-translate-de-all/verify/0 --app-directory /tmp/xj380-i18n-translate-de-all/verify/1 --app-directory /tmp/xj380-i18n-translate-de-all/verify/2 --out /tmp/xj380-i18n-translate-de-all/catalog.h`：通过。生成器要求的其他语言根文件在临时副本中为空对象；未读取或修改其他组资源，也未执行全七语言 strict。

## 术语、保留原文与歧义

- 文件/文件夹、设置、桌面、内存和小组件分别采用 Datei/Ordner、Einstellungen、Desktop、Arbeitsspeicher、Widget；完整提示使用 Sie。保留路径、协议、命令、键名、权限代码和产品名称。
- 下列 key 与英文原文相同，属于德语通用词、专名、协议/权限代码、快捷键、日期格式、标点或拼接格式，不是未翻译项：

`common.confirm`, `alarmclock.elapsed_format`, `alarmclock.hour_decrease`, `alarmclock.hour_increase`, `alarmclock.minute_decrease`, `alarmclock.minute_increase`, `alarmclock.pause`, `alarmclock.repeat_separator`, `alarmclock.start`, `alarmclock.weekday_fr`, `alarmclock.weekday_mo`, `alarmclock.weekday_sa`, `animation_demo.linear`, `busyterm.error.error_9ded5bc5`, `busyterm.window.terminal_1f8e3739`, `calendar.month_format_04`, `calendar.month_format_08`, `calendar.month_format_09`, `calendar.month_format_11`, `calendar.next_month`, `calendar.next_year`, `calendar.previous_month`, `calendar.previous_year`, `chat.chat.chat_876c2c43`, `chat.chat.xj380_chat_00688173`, `ctrlmenu.account.administrator`, `ctrlmenu.account.visitor`, `ctrlmenu.category.system`, `ctrlmenu.clock.format`, `ctrlmenu.config_apps.apps`, `ctrlmenu.config_network.dns`, `ctrlmenu.config_network.gateway`, `ctrlmenu.config_system.system`, `ctrlmenu.settings.datetime_format`, `ctrlmenu.showcase_title.browser`, `ctrlmenu.showcase_title.nut`, `ctrlmenu.showcase_title.terminal`, `ctrlmenu.ui.apps`, `ctrlmenu.ui.ok`, `ctrlmenu.ui.panel`, `desktop.date.format`, `desktop.notice.desktop`, `desktop.shortcut.terminal`, `desktop.shortcut.text`, `desktop.ui.desktop`, `desktop.ui.system`, `dock.topbar.terminal`, `dock.ui.dock`, `elfrun.ui.ok`, `filedlg.ui.dir`, `fmanager.ui.apps`, `fmanager.ui.info`, `fmanager.ui.name`, `fmanager.ui.name_8b8cef9c`, `fmanager.ui.root`, `fmanager.ui.system`, `gallery.date.year_month_day`, `gallery.text.album`, `launcher.entry_title.browser`, `launcher.entry_title.terminal`, `launcher.entry_title.xarchive`, `launcher.entry_title.xphoton`, `launcher.ui.app`, `permission_demo.identity`, `permissions.admin`, `permissions.root`, `permissions.system`, `permissions.visitor`, `shell.main.terminal_1f8e3739`, `stardust_duckchat.port`, `taskmgr.app`, `taskmgr.cpu`, `taskmgr.kernel`, `taskmgr.mutex`, `taskmgr.p_state`, `taskmgr.t_state`, `taskmgr.th`, `taskmgr.thread`, `taskmgr.threads`, `taskmgr.win`, `taskmgr.zombie`, `xarchive.ui.name`, `xarchive.ui.ok`, `xjver.kernel`, `xjver.ok`, `xjver.xingji_desktop_system`, `xphoton.control.ok`, `xphoton.dialog.hex_rgb`, `xphoton.tool_or_menu.ellipse`, `browser.ui.details`, `browser.ui.punctuation`, `browser.ui.xj380_browser`

- 日期与时间沿用现有年月日参数顺序；若改为德国惯用的日月年顺序，需代码支持重排参数。`desktop.ui.move_widgets` 的“移动”或切换布局含义需结合实际交互确认。

## 长度风险与验收

- 长提示可能超出既有布局，重点检查 `desktop.ui.welcome_to_xj380_right_click_the_desktop_to_change_widget_layout`、`ctrlmenu.config_device.us_key_mapping_is_used_by_default_layout_and_input_values_are_sav`、`installer.status_is_unavailable_the_job_may_still_be_running_keep_power_on`、`native_installer.this_mode_requires_an_existing_xj380_partition_overwrites_system`、`permission_demo.footer`、`xarchive.ui.double_click_folders_to_browse_extract_all_saves_the_en`、`xphoton.help.ctrl_wheel_zoom_space_middle_drag_pan` 和 `browser.ui.click_reload_to_try_again_for_connection_problems_check_your_netw`。
- 日期格式和日历年月顺序未通过改代码适配；主会话应结合实际界面检查控件宽度、换行和截断。

未执行功能测试，待主会话统一验收。
