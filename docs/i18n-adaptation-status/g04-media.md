# G04 图像、多媒体与截图多语言适配

状态：编译和链接通过。**未执行功能测试，待主会话统一验收**。

## 范围与修改

- xPhoton：菜单、工具、画布及颜色对话框、状态、文件对话框与快捷键帮助改用稳定 key。菜单宽度仍按显示文字测量，原有文本裁剪和控件命中区域保持一致。`user/xphoton` 是子模块，实际修改 `app.cpp`、`app.h`、`ui.cpp`。
- Gallery：相册操作、浏览、权限、错误、状态、对话框和日期格式接入稳定 key；修改 `user/gallery/app.cpp`、`app.h`、`ui.cpp`、`library.cpp`、`library.h`。与 Gallery 共用的 xPhoton 图像源码未引入重复目录或修改编解码器。
- Picturer：查看器标题、工具栏、提示、状态和错误接入稳定 key；修改 `user/picturer/picturer.cpp`。
- Snipping Tool：标题、操作提示和通知接入稳定 key，启动时读取语言，包括 `--fullscreen` 路径；修改 `user/snippingtool/snippingtool.cpp`。
- `user/audio_demo.cpp` 和 `user/mp3_decode.cpp` 没有窗口或帮助文案；输出均为串口测试结果和诊断协议，保持原样。现有 `tests/run_audio_*` 依赖 `XAudio: PASS/FAIL/SKIP`、播放进度和 `ALL PASS`；`docs/XAPI_MP3.md` 记录 `XMP3 PASS`。
- 为既有宿主测试的编译接口调整了 `tests/test_gallery.py`、`tests/test_xphoton.py`、`tests/test_screen_capture.py` 的语言接口桩；没有运行这些测试。

## 资源

`translations/{zh_CN,en_US,zh_MS}/{xphoton,gallery,picturer,snippingtool}.json` 为本组独占片段。各语言 key 数分别为 xPhoton 106、Gallery 91、Picturer 23、Snipping Tool 5；audio_demo、mp3_decode 各 0。四组的 zh_CN/en_US/zh_MS key 集合一致，zh_MS 全部复制对应中文；未修改其他语言和共享根资源。

原有中英文本按原样提取，没有新增翻译。只有单一原文、待翻译阶段处理的 key：`xphoton.dialog.hex_rgb`（`Hex RGB #`）。`gallery.date.year_month_day` 是原有 `%04d-%02u-%02u` 日期格式，两种基础语言相同，留作日期格式本地化入口。

## 保留的硬编码

- `xPhoton` 是产品名；`PNG`、`BMP`、`JPEG`、`RGB`、`px`、`KB`、百分比、坐标和缩放符号是格式、单位或数值。输入框占位符和省略号、左右/加减按钮属于符号。
- 用户文件名、路径、相册名、搜索输入、扩展名、截图文件命名、内部 `.gallery` 数据和临时/恢复文件命名均为用户数据或存储协议，保持原义。图标资源名、命令行 `--fullscreen`、进程/应用注册名与图像文件格式标记不翻译。
- 两个音频程序的全部串口行及其 PASS/FAIL、操作名、参数、状态、样本路径是诊断和测试协议，没有单独的用户界面或帮助文本。
- Gallery 日期按既有 UTC 数值转换，格式现有三参数顺序固定；没有改时区或历法。帮助/菜单快捷键文字保留原有内容。

## 编译与检查

- 按 `/tmp/xj380-i18n-build.lock` 持锁发布三语言片段，然后运行 `./ninja -f build.ninja i18n` 和 `./ninja -f build.ninja out/xphoton.elf out/gallery.elf out/picturer.elf out/snippingtool.elf out/audio-demo.elf out/mp3-decode.elf -j4`。
- 首次预检提示构建图已刷新并退出 1，日志 `/tmp/xj380-i18n-G04-build.log`；按提示持锁重跑，两条命令均退出 0，日志 `/tmp/xj380-i18n-G04-build-retry.log`。此后仅整理 xPhoton 源码的标识命名及排版，最终版本持锁复编两条命令均退出 0，日志 `/tmp/xj380-i18n-G04-build-final.log`。
- 对修改过的 Python 测试文件执行 `python3 -m py_compile` 成功；对父仓库和 xPhoton 子模块改动执行 `git diff --check` 成功。没有运行应用、宿主行为测试、QEMU、截图或镜像制作。

## 交主会话

- 本组没有引入 `<user/i18n.h>` 的原生编译单元；未发现需要修改共享接口或构建图的缺口。
- 日期格式采用现有 printf 能力，参数顺序固定，无法直接支持需要重排年月日参数的格式；翻译阶段请主会话评估共享日期格式能力。扩展语言文字长度、布局、七语言切换和回退需要统一功能验收。

## 主会话整合更新

xPhoton 资源已按用户要求移至 `user/xphoton/translations/<locale>.json`；其他图像工具的资源位置不变。
