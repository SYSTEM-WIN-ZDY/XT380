# G05：终端、Shell、网络工具

状态：编译、链接通过。**未执行功能测试，待主会话统一验收**。

## 修改范围

应用：shell、busyterm、chat、netcfg、httpget、nut、bcms-sp。修改文件：
- `user/shell/shell_main.cpp`
- `user/shell/shell_cmd.cpp`
- `user/shell/shell_editor.cpp`
- `user/shell/shell_fs.cpp`
- `user/shell/st_proto.h`
- `user/busyterm.rs`
- `user/chat.cpp`
- `user/netcfg.cpp`
- `user/httpget.cpp`
- `user/nut/main.cpp`
- `user/bcms-sp.cpp`

资源为 `translations/{zh_CN,en_US,zh_MS}/{shell,busyterm,chat,netcfg,httpget,nut,bcms_sp}.json`；无子模块修改。各应用 key 数量如下：

- bcms_sp: 2
- busyterm: 8
- chat: 27
- httpget: 59
- netcfg: 47
- nut: 33
- shell: 89

各片段 zh_CN/en_US key 集合一致，zh_MS 复制 zh_CN；其他语言未新增译文。单一原文、待补译 key：

- busyterm：`busyterm.error.shell_environment`、`busyterm.error.exec_bash`、`busyterm.error.exec_busybox`
- bcms_sp：`bcms_sp.message.secret`、`bcms_sp.message.hello`
- netcfg：`netcfg.help.dns_usage`、`netcfg.help.manual_usage`
- nut：`nut.message.d_1821083b`、`nut.message.d_347569ae`、`nut.message.d_db5946a7`、`nut.message.d_fd7108fb`、`nut.message.https_ftp_xingjisoft_com_s_48b8660a`、`nut.message.json_d_c330cc96`、`nut.message.nut_fetch_install_f1fbf46f`、`nut.message.nut_install_f325e3ca`、`nut.message.packages_2a444f80`、`nut.message.packages_json_b6a795ae`、`nut.message.s_28a70d18`、`nut.message.s_28e692b9`、`nut.message.s_62c18829`、`nut.message.s_c18fd715`、`nut.message.s_ce5ce665`、`nut.message.s_e957b97b`、`nut.message.s_f8541a11`、`nut.message.s_fcf6ece9`、`nut.message.s_s_6377835a`、`nut.message.s_s_s_15ceb899`、`nut.message.s_u_s_cad0efac`、`nut.message.text_00bc650e`、`nut.message.text_0759209f`、`nut.message.text_2c13e659`、`nut.message.text_642bd595`、`nut.message.text_6668edae`、`nut.message.text_a3c239ad`、`nut.message.text_b31e820d`、`nut.message.text_be49c812`、`nut.message.text_e2edb1e3`、`nut.message.text_e863f0c6`、`nut.message.versions_21978d7a`、`nut.message.versions_3a783dd2`

## 硬编码分类及待统一验收

- shell 的命令与参数、输入输出数据、ASCII 标识、ANSI 控制序列及终端响应保留；注释中的未启用示例不参与显示。
- busyterm 终端控制与子进程输出保持原义；chat 的用户输入和远端消息原样显示。
- netcfg 状态文件内容和 DNS 地址、命令参数保持原样；httpget 响应正文、URL、HTTP 方法及串口诊断保持原样；nut 的软件包元数据、路径、JSON 字段及 HTTP 协议内容保持原样。bcms-sp 用户输入保持原样。
- 界面固定空间、换行、用户语言切换及回退效果尚需主会话运行验收；未检查实际显示截断。
- nut、bcms-sp 和 netcfg 两条用法仅有中文原文；busyterm 三条子进程错误仅有英文原文。缺少的译文暂保留原文，上述 key 待最终翻译。

## 编译和共享问题

- 初次 `./ninja -f build.ninja i18n` 退出 1：预检刷新 build.ninja，按提示重跑。日志：`/tmp/xj380-i18n-G05-i18n.log`。
- 持共享锁重跑 `./ninja -f build.ninja i18n`：退出 0，日志 `/tmp/xj380-i18n-G05-i18n-retry.log`。
- 持同一锁运行 `./ninja -f build.ninja out/shell.elf out/busyterm.elf out/chat.elf out/netcfg.elf out/httpget.elf out/nut.elf out/bcms-sp.elf -j4`：退出 0，七个目标均已链接；日志 `/tmp/xj380-i18n-G05-build.log`。有未使用变量和函数警告，无未覆盖目标。
- 补充 busyterm 三条错误后，再次在同一锁中发布片段并运行上述 i18n 和七目标命令，均退出 0；最终日志 `/tmp/xj380-i18n-G05-i18n-final.log` 和 `/tmp/xj380-i18n-G05-build-final.log`。
- 未改共享网络运行时、XAPI、Rust 公共运行时或 Ninja 生成器。网络层错误映射仍由共享运行时提供；如需更细错误本地化请主会话统一处理。
