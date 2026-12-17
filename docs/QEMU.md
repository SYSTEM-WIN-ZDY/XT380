# 在 XJ380 桌面里用 QEMU 启动另一份 XJ380

外层 XJ380 通过 Linux x86_64 兼容层运行原版 `qemu-system-x86_64`。它使用 TCG 模拟一台
Q35 机器，从 OVMF 引导内层 XJ380，画面由 SDL 软件渲染，经 Xwayland 显示在外层桌面。
内层有独立的 GPT、ESP 和 ext4 根分区。它的磁盘是外层用户目录下的 `inner.img`。

## 打开已有演示盘

在仓库根目录运行下列命令。将 `--output` 指向含有 `outer.img` 和 `result.json` 的演示目录。

```sh
python3 -B tests/run_nested_qemu.py --mode run --output out/nested-qemu
```

1. 在外层登录 `runtimeprobe`，密码为 `wine123`。这是隔离测试盘专用的公开凭据。
2. 双击桌面的 **QEMU**。如果出现应用授权窗口，核对要启动的程序后允许。
3. 等待内层启动。如果窗口只显示左上角，拖动一次窗口边缘，让 SDL 按窗口大小缩放。
   外层最初分配的客户区为 640×480，内层进入图形模式后分辨率为 1280×768。
4. 在内层创建自己的第一个管理员账户。可以用 Tab 切换输入框，按 Enter 提交。
   演示盘会保留写入。退出前先关闭内层系统，再关闭外层，避免中断磁盘写入。

默认外层使用 2 个 vCPU、5632 MiB 内存和 GTK。可用 `--cpus`、`NESTED_MEMORY_MIB` 和
`NESTED_DISPLAY` 调整。宿主机上的 QEMU 自动选择 KVM 或 TCG，可用 `NESTED_ACCEL=kvm`
要求 KVM。内层始终使用单线程 TCG、1 个 vCPU、2048 MiB 内存和 AHCI 原始磁盘，
无需 XJ380 提供 KVM。两层均关闭网络。双层软件模拟会很慢，实测环境使用宿主机 KVM。

## 从当前源码制作新的演示盘

使用 Ubuntu amd64 构建环境，备齐项目常规构建和 GPT、FAT、ext4 制盘工具。另需本机已安装的
`qemu-system-x86`、`qemu-system-data`、`qemu-system-gui`、`qemu-system-modules-opengl`、
`seabios` 及相应依赖和版权文件。已验证的本机 QEMU 包版本为 `1:10.2.1+ds-1ubuntu3.3`。
打包脚本从本机读取这些文件，其他发行版的路径或模块布局可能不同。

```sh
python3 -B tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja all -j8
python3 -B tools/terminal_runtime.py fetch
python3 -B tools/x11_runtime.py fetch
work=$(mktemp -d /var/tmp/xj380-qemu.XXXXXXXX)
python3 -B tests/run_nested_qemu.py --mode demo --output "$work/demo"
python3 -B tests/run_nested_qemu.py --mode run --output "$work/demo"
```

两个 `fetch` 命令准备项目锁定的终端和 Xwayland 缓存，缓存齐全时可略过。制盘和验收需要
支持 Unix 权限及符号链接的 Linux 文件系统，且输出目录必须尚未创建。只有 `run` 复用已有演示盘。
脚本先封装内层磁盘，再把 QEMU、启动脚本和内层磁盘放入外层，避免递归打包。

## 自动验收

完成上面的构建和缓存准备后，可在同一终端运行以下命令。每次验收使用新的临时系统盘。

```sh
python3 -B tests/run_nested_qemu.py --mode gui --output "$work/gui" --timeout 900
```

| 模式 | 通过条件 |
| --- | --- |
| `version` | 在外层执行 QEMU，核对版本、TCG 加速器和 Q35 机型 |
| `tcg` | 另执行 64 KiB 测试固件，核对本轮随机标识及调试退出码 85 |
| `boot` | 从内层系统盘引导，核对根分区绑定、ext4 挂载、登录进程和首次创建账户的画面 |
| `desktop` | 使用预置账户，通过内层监视器输入密码，验证桌面和 Dock 进程及截图 |
| `gui` | 从外层桌面启动 QEMU，拖动窗口，在外层发送按键登录内层，并比对两层的登录和桌面画面 |

自动验收会在取证后退出虚拟机。`--timeout` 以秒计，从外层启动测试程序后开始计时。
查看 `result.json` 的 `status` 和 `mode`。演示盘只记录 `BUILT`，自动验收成功记录 `PASS`。
外层日志是 `serial.log`，内层日志和各阶段退出码在 `inner/`。图形模式可直接查看
`nested-login.png` 与 `nested-desktop.png`，并和 `inner/login.png`、`inner/desktop.png` 对照。

## 运行时和发布范围

`tools/qemu_runtime.py` 从本机 ELF 依赖和 dpkg 数据生成 `runtime.json`，记录实际使用的
包版本、来源和逐文件 SHA-256。它校验 GUI 模块的构建标记及盘内 ELF 依赖，沿用系统锁定的
glibc。QEMU 私有库位于 `/apps/qemu/lib`，启动脚本仅为该进程设置库路径。版权文件保存在
`/apps/qemu/licenses`。本机清单记录本次输入，宿主机升级后重新制盘可能得到不同版本。

QEMU 作为独立进程运行。默认系统盘和安装介质均不包含这套演示环境。测试盘含有本机软件包、
项目文件及测试账户，仅供本地验证，请勿分发。
