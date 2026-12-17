# ja_JP 翻译交付报告

本组覆盖全部应用：系统及其他应用 1577 条、xPhoton 106 条、xMuon 105 条，共 **1788 条**。资源从 `/tmp/xj380-i18n-translate-ja_JP-*` 准备后，在持有 `/tmp/xj380-i18n-build.lock` 时发布；发布前核对目标状态。两个独立应用的译文分别保留在其各自仓库。

| 资源根 / 应用 | 条目数 |
| --- | ---: |
| 系统根文件 | 3 |
| alarmclock | 62 |
| animation_demo | 4 |
| bcms_sp | 2 |
| busyterm | 8 |
| calc | 2 |
| calendar | 28 |
| ccompat_demo | 5 |
| chat | 27 |
| cp537 | 2 |
| ctrlmenu | 224 |
| desktop | 21 |
| dock | 9 |
| elfrun | 8 |
| filedlg | 14 |
| fmanager | 100 |
| gallery | 91 |
| highlight_demo | 10 |
| httpget | 59 |
| installer | 73 |
| launcher | 46 |
| login | 24 |
| msgtest | 26 |
| native_installer | 133 |
| netcfg | 47 |
| nut | 33 |
| permission_demo | 51 |
| permissions | 30 |
| picturer | 23 |
| pinyin_settings | 29 |
| pinyin_ui | 1 |
| rtld_demo | 1 |
| shell | 89 |
| snippingtool | 5 |
| stardust_duckchat | 31 |
| stardust_helloworld | 6 |
| stardust_layout | 1 |
| system_notices | 3 |
| system_ui | 14 |
| taskmgr | 46 |
| texter | 26 |
| xarchive | 143 |
| xjver | 8 |
| xmlviewer | 9 |
| 系统资源小计 | 1577 |
| xPhoton | 106 |
| xMuon | 105 |
| 总计 | 1788 |

修改文件：`translations/ja_JP.json`、上表每个应用对应的 `translations/ja_JP/*.json`、`user/xphoton/translations/ja_JP.json`、`user/browser/translations/ja_JP.json` 以及本报告。

静态校验：

- `python3 /tmp/xj380-i18n-translate-ja_JP-final/audit.py`：通过三个资源根的 UTF-8 JSON 对象、重复 key、非空字符串、NUL、标识格式、各根 zh_CN/en_US/ja_JP 的 key 集相等、跨根重复、printf 参数及完整格式符（含宽度、精度和 `%%`）、换行数量、首尾空格检查。结果 1577 + 106 + 105 = 1788，无缺项或多项。
- 持共同锁将三个根的 zh_CN、en_US、ja_JP 复制到 `/tmp/xj380-i18n-translate-ja_JP-final/catalog-input/`，其他语言仅在临时根使用空对象；以 `python3 tools/gen_i18n.py --directory /tmp/xj380-i18n-translate-ja_JP-final/catalog-input/0 --app-directory /tmp/xj380-i18n-translate-ja_JP-final/catalog-input/1 --app-directory /tmp/xj380-i18n-translate-ja_JP-final/catalog-input/2 --out /tmp/xj380-i18n-translate-ja_JP-final/catalog.h` 隔离生成成功。未读取或修改其他语言资源，未执行全七语言 strict。
- 对照源文检查保留的命令、路径、快捷键、协议及破坏性操作说明，并结合调用处核对文件容量参数、截图编辑器恢复路径及浏览器重试消息的拼接。静态检查不证明全部上下文或布局正确。

术语：文件「ファイル」、文件夹「フォルダー」、设置「設定」、终端「端末」、回收站「ごみ箱」、浏览器「ブラウザー」、权限「権限」、存档「アーカイブ」、解压「展開」。菜单和按钮使用简短表达，完整提示使用礼貌语气。

与 en_US 完全相同的 key（专名、权限身份、标准缩写、技术格式、符号或中日共通写法）：

`common.confirm`、`alarmclock.elapsed_format`、`alarmclock.hour_decrease`、`alarmclock.hour_increase`、`alarmclock.minute_decrease`、`alarmclock.minute_increase`、`alarmclock.repeat_separator`、`busyterm.error.error_9ded5bc5`、`calendar.next_month`、`calendar.next_year`、`calendar.previous_month`、`calendar.previous_year`、`ctrlmenu.account.visitor`、`ctrlmenu.clock.format`、`ctrlmenu.config_network.dns`、`ctrlmenu.settings.datetime_format`、`ctrlmenu.showcase_title.nut`、`ctrlmenu.ui.ok`、`desktop.date.format`、`dock.ui.dock`、`elfrun.ui.ok`、`filedlg.ui.dir`、`fmanager.ui.root`、`gallery.date.year_month_day`、`launcher.entry_title.xarchive`、`launcher.entry_title.xphoton`、`nut.message.s_c18fd715`、`permission_demo.identity`、`permissions.admin`、`permissions.root`、`permissions.system`、`permissions.visitor`、`pinyin_ui.name`、`shell.cmd.copyright_c_xingji_interactive_softw_f51712d0`、`shell.cmd.xingji_spaceterminal_for_xj380_relea_45c671f6`、`shell.main.copyright_c_xingji_interactive_softw_13650537`、`system_ui.minimize`、`system_ui.maximize`、`taskmgr.cpu`、`taskmgr.p_state`、`taskmgr.t_state`、`xarchive.ui.ok`、`xjver.ok`、`xphoton.control.ok`、`browser.ui.punctuation`。

歧义和长度风险：`calendar.month_format_*` 按年份加月份表达而不改变参数含义；`desktop.date.format`、`gallery.date.year_month_day` 等日期沿用固定格式，完整区域化可能需要代码支持。`login.ui.cannot_read_or_upgrade_accounts_check_the_disk_existing_accounts_`、`login.ui.usernames_can_only_use_letters_numbers_spaces_underscores_and_hyp`、`desktop.ui.welcome_to_xj380_right_click_the_desktop_to_change_widget_layout`、`permission_demo.footer`、`browser.ui.click_reload_to_try_again_for_connection_problems_check_your_netw`、`installer.the_write_outcome_is_unknown_or_quarantined_do_not_retry_automati`、`native_installer.this_mode_requires_an_existing_xj380_partition_overwrites_system`、`xarchive.ui.double_click_folders_to_browse_extract_all_saves_the_en` 可能超出固定布局，需统一验收检查。`xphoton.help.shift_constrain_size_x_swap_colors` 的 Shift 约束用「形状を制約」表述，具体工具行为宜在界面验收时核对。

未执行功能测试，待主会话统一验收。
