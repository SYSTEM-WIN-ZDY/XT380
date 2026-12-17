# XArchive 压缩文件管理器

XArchive 是 XJ380 的原生用户态 ZIP / TAR 归档工具，安装到
`/apps/system/xarchive/xarchive.elf`，本说明安装到 `/system/docs/XARCHIVE.md`。

## 图形界面

在启动器搜索“压缩”“XArchive”“zip”或“tar”，或者在原生终端输入 `xarchive`。
文件管理器、桌面和启动器中的 ZIP / TAR 文件均可打开到 XArchive。

- 在文件列表选择文件、目录，点击“添加 ZIP”或“添加 TAR”，选择输出文件名。
  目录递归打包，保留空目录；Ctrl + 单击多选，Shift + 单击选择连续范围，工具栏可全选。
- 点击“打开归档”浏览压缩包。双击归档内的目录进入，地址栏显示当前位置。
  列表显示名称、原始大小、压缩后大小和类型，状态栏显示选中数量与节省空间。
- 点击“解压全部”，在对话框中输入解压目录，再点击“确定”。默认建议在归档旁建立
  同名目录，名称冲突时使用 `_1`、`_2` 等后缀。缺少的目录自动创建。
- 点击“校验”检查 ZIP 的压缩数据和 CRC，或 TAR 的文件头校验和、条目类型与数据边界。
- 点击地址栏可输入目录或归档路径。`Enter` 打开选中项，`Backspace` 返回上级，
  `F5` 刷新，`F1` 查看帮助，`Esc` 关闭对话框或退出。

“添加”创建新归档；“解压全部”处理完整归档。当前版本不修改现有归档，也不支持只解压选中项。
界面跟随系统中英文设置。图形路径输入框使用系统原生文本控件，支持中文输入与文本编辑，
最多容纳 255 字节；更长路径可使用命令行。

## 命令行

在 XJ380 原生终端直接使用 `xarchive`，支持带空格的带引号路径：

```sh
xarchive                                  # 图形界面
xarchive /users/admin/backup.zip           # 打开归档
xarchive --gui /users/admin/Documents      # 浏览目录
xarchive -c backup.zip file.txt Documents  # ZIP 压缩，递归包含目录
xarchive -c backup.tar "My Documents"      # TAR 打包
xarchive -x backup.zip -C /users/admin/out  # 解压 ZIP
xarchive -x backup.tar -C ./out             # 解压 TAR
xarchive -x backup.zip                     # 解压到当前目录
xarchive -l backup.zip                     # 列出内容及大小
xarchive -t backup.zip                     # 检查完整性，不写入文件
xarchive --help                            # 查看完整参数
```

创建命令根据输出文件的 `.zip` 或 `.tar` 后缀选择格式，忽略后缀大小写。
可使用 `--create` / `create` / `c` / `a`、`--extract` / `extract` / `x`、
`--list` / `list` / `l`、`--test` / `test` / `t` 等同义命令。
`-C` 也可写为 `--directory`。相对路径基于进程当前工作目录。
返回码：`0` 成功，`1` 文件或格式错误，`2` 参数错误。

## 格式与文件处理

- ZIP 采用流式读写与增量 CRC 校验，不再将整个文件或压缩数据放入内存。
  写入使用 LZ77 + 固定 Huffman Deflate，不可压缩的数据块使用 Deflate 非压缩块。
  读取支持 Store、固定 / 动态 Huffman Deflate、非压缩 Deflate 块和 data descriptor。
  新 ZIP 使用 UTF-8 文件名；读取还兼容经典 CP437 文件名。
- ZIP64 支持 64 位原始大小、压缩后大小、文件头偏移、中央目录、目录结束记录和定位器。
  写入时自动在需要处启用 ZIP64，无须额外参数；兼容普通 ZIP 和外部工具生成的强制 ZIP64
  小文件归档，以及有 / 无签名的 32 / 64 位 data descriptor。
- TAR 是不压缩的归档格式。写入 ustar，长路径使用 POSIX PAX 扩展；读取支持 ustar、
  PAX 路径 / 大小记录和 GNU 长文件名。TAR 文件内容采用流式读写。
- 创建和解压均不覆盖已有文件。创建失败会删除本次产生的不完整归档；写入解压文件失败
  会删除该不完整文件。解压中途出错时，已经成功解出的文件保留。
- 输入中的输出归档自动排除；重复的顶层名称、符号链接和特殊文件会报错。
  解压拒绝绝对路径、`..`、FAT 的尾随空格 / 点别名、路径中的符号链接以及链接 / 设备条目。
  新文件采用普通文件 / 目录默认权限，不还原归档中的所有者、特殊权限或时间戳。

当前实现每个归档最多 2048 个文件 / 目录，创建时目录嵌套最多 32 层，完整路径最多
1023 字节（还需为解压目标目录留出空间）。ZIP 已移除原来的单文件 64 MiB 上限，
压缩工作区小于 1 MiB，解压采用 32 KiB 滑动窗口及固定大小的输入 / 输出缓冲，
校验操作也采用相同的流式路径。大小和偏移使用 64 位整数，仍受系统的有符号 64 位文件接口
及底层文件系统容量限制；FAT32 的单文件容量限制不会因 ZIP64 而改变。
不支持加密、多卷归档或 Deflate / Store 以外的 ZIP 算法。
TAR 写入单个文件小于 8 GiB，读取时受实际文件系统容量限制；不支持稀疏文件、链接，
或 `.tar.gz` / `.tar.xz` 等额外压缩层。TAR 路径须为有效 UTF-8。

## 构建与验证

```sh
python3 tools/gen_ninja.py --out build.ninja
ninja -f build.ninja out/xarchive.elf
ninja -f build.ninja all
python3 tests/test_xarchive.py
XARCHIVE_LARGE_TESTS=1 python3 tests/test_xarchive.py
ninja -f build.ninja vdisk
```

程序通过 XAPI 图形应用启动代码启动，带操作参数时直接执行命令行操作，不创建窗口。
主机测试使用实际 CLI、归档实现和图形界面逻辑，配合 Python `zipfile` / `tarfile` / `zlib`
进行互通检查，并启用 AddressSanitizer 和 UndefinedBehaviorSanitizer。
普通测试覆盖超过 64 MiB 的流式读写、ZIP64 记录、超过 4 GiB 的稀疏归档偏移及失败清理。
设置 `XARCHIVE_LARGE_TESTS=1` 还会实际压缩、校验、解压一个超过 4 GiB 的文件，
在 64 MiB 进程地址空间限制下执行归档操作，并通过 Python 标准库检查内容；该测试需预留
至少 5 GiB 可用磁盘空间。原生窗口显示、文件系统与进程接口需结合 QEMU 或实机验证。

格式参考：[PKWARE ZIP 规范](https://pkware.cachefly.net/webdocs/casestudies/APPNOTE.TXT)、
[RFC 1951 Deflate 规范](https://www.rfc-editor.org/rfc/rfc1951.html)。
