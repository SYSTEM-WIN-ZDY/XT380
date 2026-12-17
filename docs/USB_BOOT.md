# XJ380 持久化 U 盘系统

`./ninja -f build.ninja usb.img` 生成 `XJ380-USB.img`，用于将完整系统直接写入 U 盘。
启动后进入正常首次账号创建或登录、桌面与应用，不运行安装程序。账号、设置和串口日志
保存在 U 盘上，后续启动继续使用。默认按实际文件占用自动定容，另留至少 128 MiB 用于
账号、设置和两轮日志；实际 IMG 文件和需要烧录的范围都会缩小。现有完整系统约为 2 GiB
量级，具体以生成文件大小为准，仍建议使用至少 8 GB 的 U 盘。

## 布局与启动

镜像使用 GPT 和双 FAT32：Windows 可见的普通数据分区 `XJ380USB` 保存系统与用户数据，
独立的 64 MiB ESP `XJ380EFI` 保存默认 UEFI 引导入口、内核及根分区绑定描述符。
数据分区不提供另一个默认 EFI 入口。引导绑定使用已有的 FAT32 version-2 格式，将磁盘
GUID、两分区 GUID、FAT 卷序列号和内核校验绑定，避免启动 U 盘后误用内置 XJ380 根分区。

烧录到较大的 U 盘后，分区仍保持镜像内的固定容量，额外空间不自动分配。内核仅在主 GPT
及原镜像末尾的备份 GPT、分区表完整一致时接受该布局；校验失败仍拒绝绑定根启动。
此过程不搬移 GPT、不扩容文件系统，也不修改磁盘元数据。

FAT32 适合从 Windows 直接读取日志，单个文件须小于 4 GiB。它沿用现有 FAT 镜像的链接
实体化规则，不能提供 ext4 的 Unix 链接、权限和稀疏文件语义。镜像包含正常系统与桌面应用，
可选的大型 JDK、Node、Minecraft 等运行库仍由对应 `IMAGE_*` 构建选项决定。

USB mass-storage 的 `IOBLKSYNC` 通过 SCSI `SYNCHRONIZE CACHE (10)` 等待介质完成刷新，
与读写共用设备传输锁并保持热拔出引用。传输错误返回文件系统；安装源与硬件只读保护
仍禁止写入。命令的 IMMED、LBA 和块数均为零，语义参见
[T10 SBC-3](https://t10.org/ftp/t10/document.05/05-344r0.pdf)。不支持缓存刷新或传输失败的
设备会报告日志/文件写入错误，不把空 ioctl 返回值当作成功。

## 生成

```sh
IMAGE_TOOLCHAIN=none ./ninja -f build.ninja usb.img -j4
```

`IMAGE_TOOLCHAIN=none` 使用已准备的发行版运行库，避免将较新宿主工具链库混入锁定的
运行环境。首次准备依赖沿用项目现有 `prepare` 流程。`USB_IMAGE` 可指定其他输出文件，
`USB_SIZE_MIB` 默认 `auto`，也可显式设为 `4096` 等总容量；`USB_SPARE_MIB` 默认 128，
控制自动定容时的数据卷余量。`USB_ESP_MIB` 默认 64，`USB_WORK_DIR` 默认 `/var/tmp`。
定容使用实际 FAT 簇大小、两份 FAT 和目录分配开销，不依赖宿主文件稀疏率。
完整暂存树与分区中间文件在成功
或失败后都会清理，只保留完成的镜像，失败不会替换已有镜像。

它复用 `vdisk` 的系统暂存及现有 FAT 镜像生成器，再生成独立 ESP 和启动绑定。
`tools/make_usb_image.py` 只接受普通文件输出，不选择或写入宿主物理磁盘。

### NVIDIA Open 测试镜像

为 `USB_NVIDIA_FIRMWARE_DIR` 指定本地 R570.190 固件目录，`usb.img` 会校验选定固件的长度和
SHA-256，将它们放入数据卷的 `system/firmware/nvidia`，并写入 `nvidia-open` 启动配置。
固件文件名和准备方法见 [NVIDIA 后端说明](GRAPHICS_NVIDIA.md)。

```sh
USB_NVIDIA_FIRMWARE_DIR=/path/to/570.190 USB_NVIDIA_FAMILY=blackwell \
    USB_IMAGE=out/XJ380-NVIDIA-USB.img IMAGE_TOOLCHAIN=none \
    ./ninja -f build.ninja usb.img -j4
```

`USB_NVIDIA_FAMILY` 默认为 `blackwell`，亦可选 `ada`、`ampere`、`turing` 或 `all`。
`all` 写入四代所需的固件，共用文件只保存一份。缺失或损坏的文件会在生成镜像前终止打包。

## 使用与取日志

1. 用支持原始磁盘镜像的烧录工具，以原始镜像/DD 模式将 `.img` 写入整个 U 盘。
   此操作会覆盖该 U 盘原有分区和数据；不要将镜像作为普通文件复制进 U 盘。
2. 在笔记本启动菜单选择该 U 盘的 UEFI 入口。首次创建自己的账号，之后直接登录使用。
3. 复现全屏刷新、窗口移动等问题；需要时运行正常系统里的图形性能测试程序。
4. 从 XJ380 正常关机，再拔下 U 盘插回 Windows。打开 `XJ380USB` 数据卷，取出：
   - `var\log\xj380\serial-current.log`
   - `var\log\xj380\serial-previous.log`

日志会保留启动前期 GPU 初始化信息，并在下次启动时轮换。取日志前不要多次重启。
日志保存与容量限制详见 [串口日志](SERIAL_LOGGING.md)。旧安装镜像继续保留，U 盘镜像
作为独立文件交付。

## 验证范围

镜像生成后应核对两分区类型、绑定描述符、FAT 卷序列号、内核和图形模块的实际读回。
运行验证须通过真实 QEMU USB mass-storage 启动正常登录和桌面，并用更大容量的 USB
克隆、并存内置磁盘测试根选择；检查重启后用户数据和两轮日志的持久化。
QEMU 不提供 Intel 6300U 的真实 GPU，USB 启动通过不等于显卡性能验收通过。

启动色块第三行第七格半亮表示已进入根分区挂载而尚未返回。新内核直接在色块/进度条
下面显示两行 `ROOT:` 状态，包含分区选择、FAT 读取、内核校验的 KiB 进度及错误码。
这条输出不依赖登录、GUI、日志任务或可写的系统盘；失败后仍停机并保留最后阶段和红色
错误信息。此时 `/var/log` 中的文件可能尚未创建，或属于前一次启动。

普通绑定启动在分区扫描之前同步等待启动磁盘出现，最多进行 15 次 USB 重扫，每次先等待
100 ms，并同时检查 1.5 秒的时钟期限；控制传输本身仍有驱动既有的超时。已注册的启动
磁盘立即通过就绪检查，包括 SATA/NVMe 根盘。此时后台 USB 线程尚不能运行，因此不能
依赖登录后的热插拔来修复启动枚举。就绪检查只读取整盘 GPT 标识，完整 GPT、分区身份、
FAT 卷标识和内核内容仍由后续正常挂载流程校验。

`error=-2` 会区分未发现绑定磁盘、缺少系统分区和缺少 EFI 分区。内建 xHCI 驱动还会在
磁盘未发现时显示首个控制器的连接端口数、最后探测阶段、错误码、完成码和设备 VID/PID；
这是诊断信息，不参与磁盘身份匹配。

`tests/run_usb_desktop_qemu.py --image XJ380-USB.img --binaries out --artifact-dir /var/tmp/usb-check`
使用独立 pflash NVRAM、8 GiB 一次性 USB 克隆和可写的内置干扰盘，连续两次通过正常界面
创建账号/登录、打开文件管理器，再从 FAT 卷取回日志并比较上一轮内容。测试使用正常产品
内核，结束方式是日志写入后 QMP 退出，不声称验证了正常关机或断电恢复。测试前可用
`--firmware-code` 和 `--firmware-vars` 指定匹配的一组 OVMF code/vars 模板。
加 `--generic-platform` 会修改 QEMU 的 ACPI OEM ID，使内核采用普通硬件存储路径，覆盖
未启用模拟器专用 FAT 读取优化时的启动；它仍不能替代实机 USB 控制器验收。

`tests/run_usb_delayed_boot_qemu.py` 在固件正常读取镜像、进入产品内核之后，通过 QMP
移除 USB，再等原生枚举开始后接回同一测试盘，验证同步重扫能进入正常桌面并保存日志。
`--baseline` 用于核实旧产品内核会停在相同的根选择错误；`--never-reattach` 验证始终缺盘
时有界结束并在屏幕保留诊断。所有分支均检查输入镜像和内置干扰盘未被修改。
