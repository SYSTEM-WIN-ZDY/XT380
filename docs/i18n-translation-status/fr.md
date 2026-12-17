# 法语翻译交付

覆盖完整：系统及其他应用 1577 条，xPhoton 106 条，xMuon 105 条，共 **1788 条**；语言代码为 `fr`。

| 系统应用片段 | 条目数 |
| --- | ---: |
| 公共根资源 | 3 |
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

修改文件：`translations/fr.json`、上表各应用对应的 `translations/fr/*.json`、`user/xphoton/translations/fr.json`、`user/browser/translations/fr.json`，以及本报告。两个独立应用的译文留在各自仓库。

静态检查：

- `python3 /tmp/xj380-i18n-translate-fr-next/validate.py`：三个资源根的 zh_CN/en_US/fr 有效 UTF-8 JSON、对象与字符串类型、重复 key、NUL、各根 key 集和跨根重复、printf 签名、换行及首尾空白检查通过；三根分别为 1577/1577、106/106、105/105。
- 另用 `tools.gen_i18n.FORMAT` 逐条比较完整格式标记（含宽度、精度和 `%%`），通过。
- 在持有 `/tmp/xj380-i18n-build.lock` 时，构造仅含基础语言和 fr 的临时三根副本（其他语言在副本中为空对象），执行 `python3 tools/gen_i18n.py --directory /tmp/xj380-i18n-translate-fr-next/snapshot/0 --app-directory /tmp/xj380-i18n-translate-fr-next/snapshot/1 --app-directory /tmp/xj380-i18n-translate-fr-next/snapshot/2 --out /tmp/xj380-i18n-translate-fr-next/catalog.h`，生成通过。未执行七语言 strict；未读取或更改其他组译文。
- 发布新增片段时持共同锁，确认目标不存在且根目录无 `.dontclean`；已保留共享目录其他改动。

术语与风格：使用 Fichiers、dossier、Paramètres、Bureau、Corbeille、presse-papiers、canevas；简短菜单采用常见法语名称，完整提示以礼貌命令式表达。保留命令、协议、路径、快捷键、项目名及权限代码。

与英文原文完全相同的 key 如下。它们为产品名、权限或协议标识、格式/拼接符号，或在法语中同形的常用词（如 Terminal、Pause、Album、Image、OK）：

- `translations`：`common.confirm`、`alarmclock.elapsed_format`、`alarmclock.hour_decrease`、`alarmclock.hour_increase`、`alarmclock.minute_decrease`、`alarmclock.minute_increase`、`alarmclock.pause`、`alarmclock.repeat_separator`、`alarmclock.weekday_sa`、`busyterm.error.error_9ded5bc5`、`busyterm.window.terminal_1f8e3739`、`calendar.next_month`、`calendar.next_year`、`calendar.previous_month`、`calendar.previous_year`、`ctrlmenu.clock.format`、`ctrlmenu.config_network.dns`、`ctrlmenu.settings.datetime_format`、`ctrlmenu.showcase_title.nut`、`ctrlmenu.showcase_title.terminal`、`ctrlmenu.ui.ok`、`desktop.date.format`、`desktop.shortcut.terminal`、`desktop.ui.notes`、`dock.topbar.terminal`、`dock.ui.dock`、`elfrun.ui.ok`、`fmanager.ui.type_abdfb937`、`gallery.date.year_month_day`、`gallery.text.album`、`gallery.text.albums`、`gallery.text.photos`、`launcher.entry_title.terminal`、`launcher.entry_title.xarchive`、`launcher.entry_title.xphoton`、`permission_demo.identity`、`permissions.admin`、`permissions.root`、`permissions.system`、`shell.main.terminal_1f8e3739`、`stardust_duckchat.port`、`stardust_duckchat.message`、`taskmgr.cpu`、`taskmgr.mutex`、`taskmgr.p_state`、`taskmgr.t_state`、`taskmgr.th`、`taskmgr.thread`、`taskmgr.zombie`、`xarchive.ui.archive`、`xarchive.ui.ok`、`xarchive.ui.type`、`xjver.ok`。
- `user/xphoton/translations`：`xphoton.control.ok`、`xphoton.tool_or_menu.ellipse`、`xphoton.tool_or_menu.image`、`xphoton.tool_or_menu.rectangle`。
- `user/browser/translations`：`browser.ui.exception_2`、`browser.ui.punctuation`。

歧义：`desktop.ui.move_widgets` 中文指切换位置，英文指移动，暂用“Déplacer les widgets”，需结合交互确认。`bcms_sp.message.secret` 的“哈机密”含义不明，暂译为“ha, confidentiel”。`alarmclock.alarm_saved_for` 为拼接片段，需确认实际后接内容。日期参数顺序保持原有年-月-日；若需法国常用日-月-年顺序，需要代码支持调整参数顺序。

长度风险：`desktop.ui.welcome_to_xj380_right_click_the_desktop_to_change_widget_layout`、`desktop.notice.cannot_access_widget_settings_changes_were_not_saved`、`filedlg.status.double_click_a_folder_to_enter_click_a_file_to_select`、`login.ui.usernames_can_only_use_letters_numbers_spaces_underscores_and_hyp`、`xphoton.help.ctrl_wheel_zoom_space_middle_drag_pan`、`browser.ui.click_reload_to_try_again_for_connection_problems_check_your_netw`、`installer.the_write_outcome_is_unknown_or_quarantined_do_not_retry_automati`、`native_installer.this_mode_requires_an_existing_xj380_partition_overwrites_system`、`xarchive.ui.double_click_folders_to_browse_extract_all_saves_the_en`、`ctrlmenu.config_device.us_key_mapping_is_used_by_default_layout_and_input_values_are_sav`；需在统一验收时检查实际布局。

未执行功能测试，待主会话统一验收。
