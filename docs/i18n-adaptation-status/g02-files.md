# G02：文件与归档工具

状态：编译和链接通过（最终编译结果见下）；未执行功能测试，待主会话统一验收。

## 改动范围

- `user/fmanager/fmanager.cpp`、`fm_paint.cpp`、`fm_proto.h`：文件列表、侧栏、右键菜单、属性、进度与错误使用稳定 key；保留原有偏好刷新路径。
- `user/filedlg/filedlg.cpp`：打开/保存对话框与状态文案。
- `user/elfrun/elfrun.cpp`：窗口、提示及错误；状态缓存保存静态 key 和回退文案，重绘时重新查找，避免保存临时字符串指针。
- `user/xarchive/xarchive.cpp`、`archive.cpp`、`archive.h`、`cli.cpp`：GUI、帮助、CLI 文案和归档错误；归档错误仍复制到调用方提供的缓冲区，保留参数、路径和操作语义。
- `user/xmlviewer.cpp`：标题、控件、帮助与解析状态；保留 XML 数据显示及原有刷新行为。
- `tests/test_xarchive.py`：仅适配既有宿主测试的编译接口，提供按资源生成的翻译桩；没有执行测试。
- 资源片段为 `translations/{zh_CN,en_US,zh_MS}/{fmanager,filedlg,xarchive,elfrun,xmlviewer}.json`；未修改子模块。

## 资源和待补译

| 应用 | 每种基础语言 key 数 | 仅有一种原文、待补译 |
| --- | ---: | ---: |
| fmanager | 100 | 0 |
| filedlg | 14 | 0 |
| xarchive | 143 | 84 |
| elfrun | 8 | 0 |
| xmlviewer | 9 | 0 |

每个应用的 zh_CN/en_US key 集合一致；zh_MS 本组新增项与中文相同。未填写 zh_TW、ja_JP、fr、de；现有框架负责回退。单一原文未添加译文：下列 CLI key 原文仅英文，另一基础语言暂保留英文；下列 archive error key 原文仅中文，另一基础语言暂保留中文。

CLI：

- `xarchive.cli.archive_ok`
- `xarchive.cli.created`
- `xarchive.cli.entry_count`
- `xarchive.cli.extracted`
- `xarchive.cli.help`
- `xarchive.cli.list_header`
- `xarchive.cli.operation_failed`
- `xarchive.cli.out_of_memory`
- `xarchive.cli.output_extension`

归档错误：

- `xarchive.error.archive_info_or_destination_failed`
- `xarchive.error.archive_not_readable_file`
- `xarchive.error.archive_open_failed`
- `xarchive.error.archive_path_too_long`
- `xarchive.error.archive_stat_failed`
- `xarchive.error.archive_write_failed`
- `xarchive.error.directory_depth_exceeded`
- `xarchive.error.duplicate_top_level_name`
- `xarchive.error.extract_directory_failed_or_symlink`
- `xarchive.error.extract_directory_required`
- `xarchive.error.extract_failed`
- `xarchive.error.extract_target_exists`
- `xarchive.error.extracted_file_create_failed`
- `xarchive.error.extracted_file_exists_or_directory_unavailable`
- `xarchive.error.extracted_file_exists_or_unwritable`
- `xarchive.error.input_directory_read_failed`
- `xarchive.error.input_inaccessible`
- `xarchive.error.input_invalid_or_is_output`
- `xarchive.error.input_open_failed`
- `xarchive.error.input_path_too_long`
- `xarchive.error.invalid_create_arguments`
- `xarchive.error.invalid_extract_arguments`
- `xarchive.error.invalid_input_path`
- `xarchive.error.invalid_output_or_too_many_inputs`
- `xarchive.error.out_of_memory`
- `xarchive.error.output_create_failed`
- `xarchive.error.output_exists`
- `xarchive.error.output_path_too_long`
- `xarchive.error.symlink_input_unsupported`
- `xarchive.error.tar_data_out_of_bounds`
- `xarchive.error.tar_directory_create_failed_or_symlink`
- `xarchive.error.tar_directory_data_invalid`
- `xarchive.error.tar_end_block_invalid`
- `xarchive.error.tar_extended_header_invalid_path_or_memory`
- `xarchive.error.tar_extended_header_size_invalid`
- `xarchive.error.tar_extract_path_invalid`
- `xarchive.error.tar_header_checksum_invalid`
- `xarchive.error.tar_header_field_invalid`
- `xarchive.error.tar_list_capacity_exceeded`
- `xarchive.error.tar_missing_end_or_entry`
- `xarchive.error.tar_path_invalid`
- `xarchive.error.tar_read_or_write_failed`
- `xarchive.error.tar_too_many_extended_headers`
- `xarchive.error.tar_truncated`
- `xarchive.error.tar_unsafe_path_or_too_many_entries`
- `xarchive.error.tar_unsupported_entry`
- `xarchive.error.too_many_entries`
- `xarchive.error.unsafe_input_name`
- `xarchive.error.unsupported_input_type`
- `xarchive.error.ustar_file_too_large`
- `xarchive.error.zip64_directory_missing_or_multidisk`
- `xarchive.error.zip64_end_locator_or_disk_invalid`
- `xarchive.error.zip64_extra_invalid`
- `xarchive.error.zip_compress_or_io_failed`
- `xarchive.error.zip_data_out_of_bounds`
- `xarchive.error.zip_decompress_or_integrity_failed`
- `xarchive.error.zip_directory_data_invalid`
- `xarchive.error.zip_directory_invalid_or_too_many`
- `xarchive.error.zip_directory_record_invalid`
- `xarchive.error.zip_directory_size_mismatch`
- `xarchive.error.zip_display_limit_exceeded`
- `xarchive.error.zip_end_directory_missing`
- `xarchive.error.zip_entry_size_or_offset_out_of_bounds`
- `xarchive.error.zip_filename_or_extra_length_invalid`
- `xarchive.error.zip_filename_too_long`
- `xarchive.error.zip_header_incomplete`
- `xarchive.error.zip_input_open_failed`
- `xarchive.error.zip_local_filename_mismatch`
- `xarchive.error.zip_local_header_invalid`
- `xarchive.error.zip_local_metadata_mismatch`
- `xarchive.error.zip_path_or_size_invalid`
- `xarchive.error.zip_too_many_entries`
- `xarchive.error.zip_unsafe_filename`
- `xarchive.error.zip_unsafe_or_long_path`
- `xarchive.error.zip_unsupported_features`

## 剩余硬编码分类

- 文件名、默认新建目录名 `folder%d`、扩展名、路径、目录条目、挂载信息和文件内容是数据或行为输入，保持原义；XML 默认示例和解析树是示例/用户数据。
- 归档 CLI 的命令、选项、别名和示例参数保持原样；逐条列表记录格式、目录标记、字号单位及数值格式属于数据输出或技术符号。CLI 人类可读表头、状态、错误和完整帮助已提供资源入口，翻译时必须保留命令语法。
- `Markdown`、`FAT`、`ext4`、B/KiB 等格式名与单位，以及图标名、路径分隔符、折叠符号和快捷键符号为技术标识或界面符号；资源路径、注册 ID、内部字符串及格式拼接不作为可翻译文案。
- 固定宽度控件和状态缓冲沿用既有裁剪与布局，长译文及 UTF-8 的实际显示效果需主会话验收；本轮未验证交互或语言切换。

## 编译与静态检查

- 持有 `/tmp/xj380-i18n-build.lock` 发布三语言片段，执行 `./ninja -f build.ninja i18n`，再执行 `./ninja -f build.ninja out/fmanager.elf out/filedlg.elf out/xarchive.elf out/elfrun.elf -j4`。首次预检刷新构建图并要求重跑，记录于 `/tmp/xj380-i18n-G02-work/build.log`；成功重试及 XML 检查记录于 `/tmp/xj380-i18n-G02-work/build-retry.log`，语义化错误键后的记录为 `/tmp/xj380-i18n-G02-work/final-build.log`；修正宿主格式告警后的最终目录生成、四目标编译链接及 XML 隔离编译链接均退出 0，日志为 `/tmp/xj380-i18n-G02-work/final-retry.log`。
- XML Viewer 没有独立目标：从现有 elfrun 的实际 Ninja 命令取得同样的编译和链接参数，将输入及全部新产物改为 `/tmp/xj380-i18n-G02-work/xmlviewer.o` 和 `xmlviewer.elf`；完整命令与输出在上述构建日志以及 `/tmp/xj380-i18n-G02-work/xml-build.sh`。未修改共享构建规则。
- 宿主兼容编译：使用 `g++ -std=c++11 -O1 -g -Wall -Wextra -Werror`，分别链接 XArchive CLI 和 streaming harness 到组专用临时目录，不运行产物。首次发现三处格式安全告警，见 `/tmp/xj380-i18n-G02-work/host-build.log`；修正后退出 0，见 `/tmp/xj380-i18n-G02-work/host-build-retry.log`。GUI 宿主 harness 未编译或执行，留待主会话验收。
- `python3 -m py_compile tests/test_xarchive.py` 退出 0；`git diff --check` 对本组已跟踪文件通过。
- XArchive 继续使用现有 Ninja 规则中的 `-mgeneral-regs-only -mno-red-zone`；没有改动安全选项。

## 主会话事项

- 新增译文与七语言完整性检查留待翻译阶段，重点补齐上述 84 个单一原文 key。
- 统一执行功能、布局、语言切换和回归验收；宿主 GUI harness 的新翻译桩也需随既有测试一起验证。
- 本组没有新增原生 `<user/i18n.h>` 编译单元，也没有请求修改共享接口或构建依赖。
