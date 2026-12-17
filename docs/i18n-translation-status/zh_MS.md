# zh_MS 翻译交付记录

## 风格与范围

- zh_MS 是项目自定义的“微软式中文梗”，并非微软官方译法。采用英文错义、逐词拆译、英语顺序、名词化及被动结构；例如 Terminal → 航站楼、Desktop → 桌子的顶部、Refresh → 重新新鲜、Memory → 记忆、Save → 保留。
- 使用“固定”“接近”“显示器”“次数”等错义，但保留确认/取消、允许/拒绝、成功/失败、权限对象、数据擦除范围和数值。协议、路径、命令、快捷键、产品名及 printf 参数保留。
- dock.json 与 desktop.json 为只读样例，未修改；其余资源逐项对照中英文与用途处理，独立应用留在各自仓库。

## 覆盖

| 资源 | 条目 | 值发生变化 | 备注 |
| --- | ---: | ---: | --- |
| `translations/zh_MS.json` | 3 | 1 |  |
| `translations/zh_MS/alarmclock.json` | 62 | 47 |  |
| `translations/zh_MS/animation_demo.json` | 4 | 4 |  |
| `translations/zh_MS/bcms_sp.json` | 2 | 1 |  |
| `translations/zh_MS/busyterm.json` | 8 | 8 |  |
| `translations/zh_MS/calc.json` | 2 | 2 |  |
| `translations/zh_MS/calendar.json` | 28 | 28 |  |
| `translations/zh_MS/ccompat_demo.json` | 5 | 5 |  |
| `translations/zh_MS/chat.json` | 27 | 24 |  |
| `translations/zh_MS/cp537.json` | 2 | 2 |  |
| `translations/zh_MS/ctrlmenu.json` | 224 | 199 |  |
| `translations/zh_MS/desktop.json` | 21 | 0 | 样例只读 |
| `translations/zh_MS/dock.json` | 9 | 0 | 样例只读 |
| `translations/zh_MS/elfrun.json` | 8 | 6 |  |
| `translations/zh_MS/filedlg.json` | 14 | 11 |  |
| `translations/zh_MS/fmanager.json` | 100 | 87 |  |
| `translations/zh_MS/gallery.json` | 91 | 86 |  |
| `translations/zh_MS/highlight_demo.json` | 10 | 9 |  |
| `translations/zh_MS/httpget.json` | 59 | 59 |  |
| `translations/zh_MS/installer.json` | 73 | 72 |  |
| `translations/zh_MS/launcher.json` | 46 | 44 |  |
| `translations/zh_MS/login.json` | 24 | 24 |  |
| `translations/zh_MS/msgtest.json` | 26 | 14 |  |
| `translations/zh_MS/native_installer.json` | 133 | 133 |  |
| `translations/zh_MS/netcfg.json` | 47 | 47 |  |
| `translations/zh_MS/nut.json` | 33 | 24 |  |
| `translations/zh_MS/permission_demo.json` | 51 | 41 |  |
| `translations/zh_MS/permissions.json` | 30 | 27 |  |
| `translations/zh_MS/picturer.json` | 23 | 22 |  |
| `translations/zh_MS/pinyin_settings.json` | 29 | 27 |  |
| `translations/zh_MS/pinyin_ui.json` | 1 | 0 |  |
| `translations/zh_MS/rtld_demo.json` | 1 | 1 |  |
| `translations/zh_MS/shell.json` | 89 | 83 |  |
| `translations/zh_MS/snippingtool.json` | 5 | 5 |  |
| `translations/zh_MS/stardust_duckchat.json` | 31 | 31 |  |
| `translations/zh_MS/stardust_helloworld.json` | 6 | 6 |  |
| `translations/zh_MS/stardust_layout.json` | 1 | 1 |  |
| `translations/zh_MS/system_notices.json` | 3 | 3 |  |
| `translations/zh_MS/system_ui.json` | 14 | 13 |  |
| `translations/zh_MS/taskmgr.json` | 46 | 41 |  |
| `translations/zh_MS/texter.json` | 26 | 24 |  |
| `translations/zh_MS/xarchive.json` | 143 | 99 |  |
| `translations/zh_MS/xjver.json` | 8 | 7 |  |
| `translations/zh_MS/xmlviewer.json` | 9 | 9 |  |
| `user/xphoton/translations/zh_MS.json` | 106 | 87 |  |
| `user/browser/translations/zh_MS.json` | 105 | 102 |  |

系统资源 1577 条（含 30 条只读样例），xPhoton 106 条，xMuon 105 条，总计 **1788 条**；样例之外审查 1758 条，其中值发生变化 1566 条。未变化不代表跳过：下方逐项记录保留理由。

## 静态检查

- `python3 /tmp/xj380-i18n-translate-zh_MS-work/check.py`：三个资源根的 UTF-8 JSON、重复键、值类型、NUL、各根键集合、跨根重复、printf 参数、换行和首尾空格已检查。唯一格式宽度差异是只读样例 `desktop.date.format`：原样例使用 `%d` 三次，英文源使用 `%04d/%02d/%02d`；参数类型与顺序相同，样例按要求未改。
- `python3 tools/gen_i18n.py --directory /tmp/xj380-i18n-translate-zh_MS-work/generate/base --app-directory /tmp/xj380-i18n-translate-zh_MS-work/generate/xphoton --app-directory /tmp/xj380-i18n-translate-zh_MS-work/generate/browser --out /tmp/xj380-i18n-translate-zh_MS-work/catalog.h`：通过。临时副本只含中英文和本组译文，其他语言为生成器所需空对象；未使用全语言 strict。
- 命令、路径和快捷键另作静态检查；长文案及按钮可能带来布局风险，需主会话验收。日期顺序沿用各资源现有参数语义，不提出代码改动。
- **未执行功能测试，待主会话统一验收**。

## 保留原值的条目

以下逐项列出与改写前相同的非样例值。短按钮、错误条件和技术标识优先保持操作可辨；并非将其当作未检查的缺译。

- `common.cancel`：保留操作方向、权限对象或技术错误条件。
- `common.confirm`：保留操作方向、权限对象或技术错误条件。
- `alarmclock.cancel`：保留操作方向、权限对象或技术错误条件。
- `alarmclock.delete`：保留操作方向、权限对象或技术错误条件。
- `alarmclock.elapsed_format`：保留专名、协议、命令、数字、占位符或拼接边界。
- `alarmclock.hour_decrease`：保留专名、协议、命令、数字、占位符或拼接边界。
- `alarmclock.hour_increase`：保留专名、协议、命令、数字、占位符或拼接边界。
- `alarmclock.minute_decrease`：保留专名、协议、命令、数字、占位符或拼接边界。
- `alarmclock.minute_increase`：保留专名、协议、命令、数字、占位符或拼接边界。
- `alarmclock.repeat_separator`：保留专名、协议、命令、数字、占位符或拼接边界。
- `alarmclock.weekday_fr`：保留短标签以维持操作可辨性。
- `alarmclock.weekday_mo`：保留短标签以维持操作可辨性。
- `alarmclock.weekday_sa`：保留短标签以维持操作可辨性。
- `alarmclock.weekday_su`：保留短标签以维持操作可辨性。
- `alarmclock.weekday_th`：保留短标签以维持操作可辨性。
- `alarmclock.weekday_tu`：保留短标签以维持操作可辨性。
- `alarmclock.weekday_we`：保留短标签以维持操作可辨性。
- `bcms_sp.message.secret`：保留专名、协议、命令、数字、占位符或拼接边界。
- `chat.chat.chat_876c2c43`：保留短标签以维持操作可辨性。
- `chat.chat.me_ff1166c7`：保留短标签以维持操作可辨性。
- `chat.chat.xj380_chat_00688173`：保留专名、协议、命令、数字、占位符或拼接边界。
- `ctrlmenu.account.close`：保留短标签以维持操作可辨性。
- `ctrlmenu.account.verify`：保留短标签以维持操作可辨性。
- `ctrlmenu.config_appearance.restore_default`：保留短标签以维持操作可辨性。
- `ctrlmenu.config_device.apply`：保留短标签以维持操作可辨性。
- `ctrlmenu.config_language.language`：保留短标签以维持操作可辨性。
- `ctrlmenu.config_network.apply`：保留短标签以维持操作可辨性。
- `ctrlmenu.config_network.dns`：保留专名、协议、命令、数字、占位符或拼接边界。
- `ctrlmenu.config_network.edit`：保留短标签以维持操作可辨性。
- `ctrlmenu.config_network.gateway`：保留短标签以维持操作可辨性。
- `ctrlmenu.config_network.restart_dhcp`：保留专名、协议、命令、数字、占位符或拼接边界。
- `ctrlmenu.config_time.1_hour`：保留专名、协议、命令、数字、占位符或拼接边界。
- `ctrlmenu.config_time.1_hour_2`：保留专名、协议、命令、数字、占位符或拼接边界。
- `ctrlmenu.config_time.30_minutes`：保留专名、协议、命令、数字、占位符或拼接边界。
- `ctrlmenu.config_time.30_minutes_2`：保留专名、协议、命令、数字、占位符或拼接边界。
- `ctrlmenu.settings.browse`：保留短标签以维持操作可辨性。
- `ctrlmenu.showcase_title.nut`：保留专名、协议、命令、数字、占位符或拼接边界。
- `ctrlmenu.ui.cancel`：保留操作方向、权限对象或技术错误条件。
- `ctrlmenu.ui.ok`：保留短标签以维持操作可辨性。
- `ctrlmenu.weekday.friday`：保留短标签以维持操作可辨性。
- `ctrlmenu.weekday.monday`：保留短标签以维持操作可辨性。
- `ctrlmenu.weekday.saturday`：保留短标签以维持操作可辨性。
- `ctrlmenu.weekday.sunday`：保留短标签以维持操作可辨性。
- `ctrlmenu.weekday.thursday`：保留短标签以维持操作可辨性。
- `ctrlmenu.weekday.tuesday`：保留短标签以维持操作可辨性。
- `ctrlmenu.weekday.wednesday`：保留短标签以维持操作可辨性。
- `elfrun.ui.cancel`：保留操作方向、权限对象或技术错误条件。
- `elfrun.ui.ok`：保留短标签以维持操作可辨性。
- `filedlg.ui.cancel`：保留操作方向、权限对象或技术错误条件。
- `filedlg.ui.dir`：保留操作方向、权限对象或技术错误条件。
- `filedlg.ui.open`：保留操作方向、权限对象或技术错误条件。
- `fmanager.ui.copy`：保留短标签以维持操作可辨性。
- `fmanager.ui.delete`：保留操作方向、权限对象或技术错误条件。
- `fmanager.ui.executable`：保留短标签以维持操作可辨性。
- `fmanager.ui.file`：保留操作方向、权限对象或技术错误条件。
- `fmanager.ui.file_60c6fe63`：保留操作方向、权限对象或技术错误条件。
- `fmanager.ui.folder`：保留短标签以维持操作可辨性。
- `fmanager.ui.folder_is_not_empty`：保留短标签以维持操作可辨性。
- `fmanager.ui.paste`：保留短标签以维持操作可辨性。
- `fmanager.ui.path_does_not_exist`：保留操作方向、权限对象或技术错误条件。
- `fmanager.ui.path_is_too_long`：保留操作方向、权限对象或技术错误条件。
- `fmanager.ui.read_only`：保留操作方向、权限对象或技术错误条件。
- `fmanager.ui.target_already_exists`：保留操作方向、权限对象或技术错误条件。
- `fmanager.ui.the_path_is_too_long`：保留操作方向、权限对象或技术错误条件。
- `gallery.date.year_month_day`：保留专名、协议、命令、数字、占位符或拼接边界。
- `gallery.text.cancel`：保留操作方向、权限对象或技术错误条件。
- `gallery.text.delete`：保留操作方向、权限对象或技术错误条件。
- `gallery.text.flip`：保留短标签以维持操作可辨性。
- `gallery.text.select`：保留短标签以维持操作可辨性。
- `highlight_demo.status`：保留专名、协议、命令、数字、占位符或拼接边界。
- `installer.close`：保留短标签以维持操作可辨性。
- `launcher.ui.file`：保留操作方向、权限对象或技术错误条件。
- `launcher.ui.folder`：保留短标签以维持操作可辨性。
- `msgtest.compat_title`：保留专名、协议、命令、数字、占位符或拼接边界。
- `msgtest.overflow_first_title`：保留专名、协议、命令、数字、占位符或拼接边界。
- `msgtest.overflow_second_title`：保留专名、协议、命令、数字、占位符或拼接边界。
- `msgtest.overflow_third_title`：保留专名、协议、命令、数字、占位符或拼接边界。
- `msgtest.overflow_fourth_title`：保留专名、协议、命令、数字、占位符或拼接边界。
- `msgtest.overflow_fourth_text`：保留专名、协议、命令、数字、占位符或拼接边界。
- `msgtest.path_icon_title`：保留操作方向、权限对象或技术错误条件。
- `msgtest.action_text`：保留专名、协议、命令、数字、占位符或拼接边界。
- `msgtest.action_a`：保留专名、协议、命令、数字、占位符或拼接边界。
- `msgtest.action_b`：保留专名、协议、命令、数字、占位符或拼接边界。
- `msgtest.close_title`：保留短标签以维持操作可辨性。
- `msgtest.close_text`：保留专名、协议、命令、数字、占位符或拼接边界。
- `nut.message.d_347569ae`：保留专名、协议、命令、数字、占位符或拼接边界。
- `nut.message.d_fd7108fb`：保留专名、协议、命令、数字、占位符或拼接边界。
- `nut.message.s_28a70d18`：保留专名、协议、命令、数字、占位符或拼接边界。
- `nut.message.s_28e692b9`：保留专名、协议、命令、数字、占位符或拼接边界。
- `nut.message.s_c18fd715`：保留专名、协议、命令、数字、占位符或拼接边界。
- `nut.message.s_e957b97b`：保留专名、协议、命令、数字、占位符或拼接边界。
- `nut.message.s_s_6377835a`：保留专名、协议、命令、数字、占位符或拼接边界。
- `nut.message.s_s_s_15ceb899`：保留专名、协议、命令、数字、占位符或拼接边界。
- `nut.message.text_be49c812`：保留短标签以维持操作可辨性。
- `permission_demo.identity`：保留操作方向、权限对象或技术错误条件。
- `permission_demo.button.fork_exec`：保留操作方向、权限对象或技术错误条件。
- `permission_demo.button.spawn_inherited`：保留操作方向、权限对象或技术错误条件。
- `permission_demo.bit.0`：保留操作方向、权限对象或技术错误条件。
- `permission_demo.bit.1`：保留操作方向、权限对象或技术错误条件。
- `permission_demo.bit.2`：保留操作方向、权限对象或技术错误条件。
- `permission_demo.bit.3`：保留操作方向、权限对象或技术错误条件。
- `permission_demo.bit.4`：保留操作方向、权限对象或技术错误条件。
- `permission_demo.bit.5`：保留操作方向、权限对象或技术错误条件。
- `permission_demo.bit.6`：保留操作方向、权限对象或技术错误条件。
- `permissions.approve`：保留操作方向、权限对象或技术错误条件。
- `permissions.deny`：保留操作方向、权限对象或技术错误条件。
- `permissions.executable`：保留操作方向、权限对象或技术错误条件。
- `picturer.text.open`：保留短标签以维持操作可辨性。
- `pinyin_settings.close`：保留短标签以维持操作可辨性。
- `pinyin_settings.confirm_clear`：保留操作方向、权限对象或技术错误条件。
- `pinyin_ui.name`：保留短标签以维持操作可辨性。
- `shell.cmd.copyright_c_xingji_interactive_softw_f51712d0`：保留专名、协议、命令、数字、占位符或拼接边界。
- `shell.cmd.ls_dir_list_directory_contents_6c18ab97`：保留操作方向、权限对象或技术错误条件。
- `shell.fs.current_directory_s_4899e0e0`：保留操作方向、权限对象或技术错误条件。
- `shell.fs.file_873b4b0f`：保留操作方向、权限对象或技术错误条件。
- `shell.fs.folder_c0dae5c3`：保留短标签以维持操作可辨性。
- `shell.main.copyright_c_xingji_interactive_softw_13650537`：保留专名、协议、命令、数字、占位符或拼接边界。
- `system_ui.close`：保留短标签以维持操作可辨性。
- `taskmgr.cpu`：保留专名、协议、命令、数字、占位符或拼接边界。
- `taskmgr.mutex`：保留短标签以维持操作可辨性。
- `taskmgr.p_state`：保留短标签以维持操作可辨性。
- `taskmgr.t_state`：保留短标签以维持操作可辨性。
- `taskmgr.th`：保留短标签以维持操作可辨性。
- `texter.open`：保留短标签以维持操作可辨性。
- `texter.open_file`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.directory_depth_exceeded`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.duplicate_top_level_name`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.input_path_too_long`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.invalid_create_arguments`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.invalid_input_path`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.invalid_output_or_too_many_inputs`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.output_path_too_long`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.tar_data_out_of_bounds`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.tar_directory_data_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.tar_end_block_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.tar_extended_header_size_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.tar_header_checksum_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.tar_header_field_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.tar_list_capacity_exceeded`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.tar_missing_end_or_entry`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.tar_path_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.tar_too_many_extended_headers`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.unsafe_input_name`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.unsupported_input_type`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.ustar_file_too_large`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_data_out_of_bounds`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_directory_data_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_directory_record_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_directory_size_mismatch`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_entry_size_or_offset_out_of_bounds`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_filename_or_extra_length_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_filename_too_long`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_header_incomplete`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_local_filename_mismatch`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_local_header_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_local_metadata_mismatch`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_path_or_size_invalid`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_too_many_entries`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_unsafe_filename`：保留操作方向、权限对象或技术错误条件。
- `xarchive.error.zip_unsafe_or_long_path`：保留操作方向、权限对象或技术错误条件。
- `xarchive.ui.add_tar`：保留专名、协议、命令、数字、占位符或拼接边界。
- `xarchive.ui.add_zip`：保留专名、协议、命令、数字、占位符或拼接边界。
- `xarchive.ui.cancel`：保留操作方向、权限对象或技术错误条件。
- `xarchive.ui.file`：保留操作方向、权限对象或技术错误条件。
- `xarchive.ui.folder`：保留短标签以维持操作可辨性。
- `xarchive.ui.help`：保留短标签以维持操作可辨性。
- `xarchive.ui.name`：保留短标签以维持操作可辨性。
- `xarchive.ui.ok`：保留短标签以维持操作可辨性。
- `xarchive.ui.size`：保留短标签以维持操作可辨性。
- `xjver.ok`：保留短标签以维持操作可辨性。
- `xphoton.control.cancel`：保留操作方向、权限对象或技术错误条件。
- `xphoton.control.ok`：保留短标签以维持操作可辨性。
- `xphoton.control.open`：保留短标签以维持操作可辨性。
- `xphoton.control.replace_s`：保留专名、协议、命令、数字、占位符或拼接边界。
- `xphoton.menu.copy_ctrl_c`：保留专名、协议、命令、数字、占位符或拼接边界。
- `xphoton.menu.deselect_esc`：保留专名、协议、命令、数字、占位符或拼接边界。
- `xphoton.menu.exit`：保留短标签以维持操作可辨性。
- `xphoton.menu.flip_horizontal`：保留短标签以维持操作可辨性。
- `xphoton.menu.flip_vertical`：保留短标签以维持操作可辨性。
- `xphoton.text.custom_color`：保留短标签以维持操作可辨性。
- `xphoton.tool_or_menu.edit`：保留短标签以维持操作可辨性。
- `xphoton.tool_or_menu.ellipse`：保留短标签以维持操作可辨性。
- `xphoton.tool_or_menu.eraser`：保留短标签以维持操作可辨性。
- `xphoton.tool_or_menu.file`：保留操作方向、权限对象或技术错误条件。
- `xphoton.tool_or_menu.help`：保留短标签以维持操作可辨性。
- `xphoton.tool_or_menu.image`：保留短标签以维持操作可辨性。
- `xphoton.tool_or_menu.pencil`：保留短标签以维持操作可辨性。
- `xphoton.tool_or_menu.rectangle`：保留短标签以维持操作可辨性。
- `xphoton.tool_or_menu.select`：保留短标签以维持操作可辨性。
- `browser.ui.attempts_u`：保留专名、协议、命令、数字、占位符或拼接边界。
- `browser.ui.connection_information`：保留短标签以维持操作可辨性。
- `browser.ui.no_content`：保留短标签以维持操作可辨性。

## 长度复核候选

以下为单行超过 100 字符的资源，建议结合实际界面检查：

- 无单行超过 100 字符的译文；较窄按钮仍需结合界面检查。
