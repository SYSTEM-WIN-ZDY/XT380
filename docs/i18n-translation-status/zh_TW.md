# zh_TW 翻譯交付

已發布 1788 條：系統與其他應用 1577 條（共用根檔 3 條及 43 個應用片段 1574 條）、xPhoton 106 條、xMuon 105 條。資源分別位於 `translations/zh_TW.json`、`translations/zh_TW/*.json`、`user/xphoton/translations/zh_TW.json` 和 `user/browser/translations/zh_TW.json`；兩個獨立應用的資源留在各自倉庫。

各應用條數：alarmclock 62、animation_demo 4、bcms_sp 2、busyterm 8、calc 2、calendar 28、ccompat_demo 5、chat 27、cp537 2、ctrlmenu 224、desktop 21、dock 9、elfrun 8、filedlg 14、fmanager 100、gallery 91、highlight_demo 10、httpget 59、installer 73、launcher 46、login 24、msgtest 26、native_installer 133、netcfg 47、nut 33、permission_demo 51、permissions 30、picturer 23、pinyin_settings 29、pinyin_ui 1、rtld_demo 1、shell 89、snippingtool 5、stardust_duckchat 31、stardust_helloworld 6、stardust_layout 1、system_notices 3、system_ui 14、taskmgr 46、texter 26、xarchive 143、xjver 8、xmlviewer 9。另有共用 3、xPhoton 106、xMuon 105。

## 靜態校驗

- `flock /tmp/xj380-i18n-build.lock python3 /tmp/xj380-i18n-translate-zh_TW-work/validate_publish.py`：通過。持同一鎖核對目標空白狀態、檢查並發布全部 46 個檔案；未刪除鎖檔。檢查 UTF-8 JSON 物件、重複 key、字串、非空值、NUL、每根與中英文基準 key 集、跨根重複、printf 的完整格式（含寬度、精度和 `%%`）、換行數與首尾拼接空格。
- 上述腳本在 `/tmp/xj380-i18n-translate-zh_TW-work/verify/` 建立只含 zh_CN、en_US、zh_TW 資源的副本；其他四種語言僅以空物件供生成器讀取。執行 `python3 tools/gen_i18n.py --directory <副本系統根> --app-directory <副本 xPhoton 根> --app-directory <副本 xMuon 根> --out <副本 catalog.h>`，生成通過，未改寫共享 `out/`，也未執行七語言 strict。
- 發布後在共同鎖內逐檔比對 46 個正式檔案與已檢查譯稿，全部一致。命令語法與路徑另作檢查，包括 shell 的 `s /old/new/`；實際操作與畫面仍待統一驗收。

## 術語與保留原文

使用「檔案、資料夾、設定、儲存、剪貼簿、滑鼠、記憶體、視窗、行程、執行緒、網路、伺服器、相簿」；依上下文區分「套用」與「應用程式」。本組資源中沒有地區名稱或語言顯示名條目；有關顯示名遵循「繁體中文（中國台灣）」。命令、路徑、協定、權限代碼、快捷鍵和產品名稱保留原義。

與英文基準完全相同的 key：`alarmclock.elapsed_format`、`alarmclock.hour_decrease`、`alarmclock.hour_increase`、`alarmclock.minute_decrease`、`alarmclock.minute_increase`、`alarmclock.repeat_separator`、`bcms_sp.message.hello`、`ctrlmenu.config_network.dns`、`ctrlmenu.showcase_title.nut`、`dock.ui.dock`、`gallery.date.year_month_day`、`highlight_demo.message_4`、`netcfg.help.dns_usage`、`netcfg.help.manual_usage`、`nut.message.s_28e692b9`、`nut.message.s_c18fd715`、`nut.message.s_e957b97b`、`system_ui.minimize`、`system_ui.maximize`、`taskmgr.cpu`、`xphoton.dialog.hex_rgb`。其中時間格式、按鍵、分隔空格、DNS 指令和格式參數屬機器語法；DNS、CPU、Nut、Dock、Hex RGB 為技術或產品名稱；其餘為中英文基準本來共用的中文詞句。

## 歧義與版面風險

- `fmanager.ui.properties` 譯為「內容」，具體視窗語境需確認是否宜用「屬性」；`fmanager.ui.mode_0` 依中文基準譯為「權限」，英文基準為 Mode。
- 日期 `desktop.date.format`、`ctrlmenu.clock.format`、`ctrlmenu.settings.datetime_format` 保留年月日參數順序與英文基準的寬度；其他日期順序變更若有需要須由程式支援，未改程式。
- `installer.all_partitions_and_existing_data_on_this_target_will_be_removed`、`native_installer.this_mode_requires_an_existing_xj380_partition_overwrites_system`、`permissions.your_choice_is_remembered_for_this_user_and_executable`、`fmanager.ui.permission_denied_files_were_not_copied_or_deleted`、`xphoton.text.use_1_8192_per_side_at_most_8_388_608_pixels`、`browser.ui.click_reload_to_try_again_for_connection_problems_check_your_netw` 和 `xarchive.ui.test_passed_zip_contents_and_crcs_or_tar_headers_and_bo` 為較長提示，需在實際版面檢查截斷或換行。

未执行功能测试，待主会话统一验收。
