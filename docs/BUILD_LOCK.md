# 构建暂停标记 `.dontclean`

项目根目录存在 `.dontclean` 时，表示当前有人使用工作区，不接受新的构建、清理或其他
Ninja 操作。它是手动协作标记，不会被自动删除或过期，也不提交到 Git。

## 使用

先等待已经启动的构建或清理结束，再在项目根目录创建标记：

```bash
touch .dontclean
```

需要时可以在文件中记录使用者和用途；程序只检查是否存在，不读取或执行文件内容。
此时通过项目入口执行任何命令都会返回非零状态，并提示“项目正在使用”：

```bash
./ninja all
./ninja clean
./ninja -t clean
./ninja -t cleandead
./ninja -n all
./ninja --help
```

使用结束后，由使用者确认并手动解除：

```bash
rm .dontclean
./ninja all
```

不要替其他使用者自动删除标记。即使 `.dontclean` 是目录或悬空符号链接，也视为正在使用。

## 入口与保护范围

统一使用根目录的 `./ninja`，参数与系统 Ninja 相同，包括 `-f`、`-C`、`-j` 和 `-t`。
包装入口先检查所属项目根目录的标记，确认未暂停后才启动 PATH 中的系统 Ninja；
有标记时不启动 Ninja，也不会写入 Ninja 日志、更新构建图或运行清理。

如果希望当前终端仍使用 `ninja` 的写法，可在项目根目录执行：

```bash
export PATH="$PWD:$PATH"
ninja all
```

该 PATH 设置只作用于当前终端及其子进程；新终端应重新设置，或始终使用 `./ninja`。
包装入口会跳过自身，避免递归调用。

生成器 `tools/gen_ninja.py` 和命令入口 `tools/ninja_build.py` 也会在操作前检查标记，
因此直接调用这些脚本以及普通 `ninja clean`、目标编译也受到保护。已有生成图中的
强制预检查会运行生成器；无须为了检查锁而提前编译项目。

系统原生 Ninja 的 `-t clean`、`-t cleandead` 等内置工具绕过项目规则，`-n` 不执行规则。
因此不能只依靠生成器保护这些调用：需要使用 `./ninja` 或上面的 PATH 配置。
直接调用 `/usr/bin/ninja` 等系统程序仍会绕过包装入口，项目不能修改它的内置行为。
相关语义见 [Ninja 官方文档](https://ninja-build.org/manual.html#_extra_tools)。

标记不终止已经运行的编译器、清理程序或 QEMU，也不能撤回已完成的文件删除。
放置标记前应协调当前任务结束；看到他人的标记后停止新的构建操作。

## 验证

```bash
python3 -m unittest discover -s tests -p test_build_guard.py
```

测试使用临时项目和真实 Ninja 小构建图，核对加锁时产物、清理哨兵、构建图和日志不被
改动，并核对解除标记后能够正常构建和清理。测试不会清理真实项目或创建真实根目录标记。

本次专项 11 项全部通过；完整生成图的 721 个目标通过系统 Ninja 解析。
安装打包配置 6 项和工具探测 8 项回归通过。首次运行生成器测试时 27 项通过，另有一条
`test_product_input_is_initialized_synchronously_before_graphics_worker` 在 `dlmain` 内
查找已移入辅助函数的初始化语句而失败；该失败可在当时修改前的 HEAD 源码中复现。
