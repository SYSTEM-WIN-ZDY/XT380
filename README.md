# XJ380 操作系统

XJ380（Code Singularity）是 XINGJI 工作室开发的 x86-64 操作系统，采用 UEFI 引导和单体内核。

## 系统特性

- 原生桌面提供窗口管理、文件管理器、终端和中文输入法。原生应用以 ELF 格式运行，通过 XAPI 调用系统服务。内核支持加载 `.sys` 模块。
- 文件系统支持 FAT32 和带日志的 ext4 读写。默认磁盘镜像包含 ext4 系统根分区和 FAT32 EFI 系统分区。
- Linux x86-64 兼容层可运行部分 Linux 应用。完整 ext4 镜像集成 Xwayland 和 Wine x64。

## 快速开始

### 准备构建环境

在 Linux 或 WSL 中构建。以下安装命令以 Ubuntu 24.04 为例。

```bash
sudo apt update
sudo apt install -y git build-essential clang lld libclang-rt-18-dev nasm \
    gcc-mingw-w64-x86-64 python3 ninja-build curl zstd \
    mtools dosfstools gdisk e2fsprogs qemu-system-x86 qemu-utils xorriso
```

用 `rustup` 安装 Rust 稳定版，再添加 XJ380 所用的裸机编译目标。安装方法见 [Rust 官方文档](https://rust-lang.org/tools/install/)。

```bash
rustup target add x86_64-unknown-none
```

### 编译系统

在仓库根目录初始化子模块、生成 Ninja 构建图并编译。

```bash
git submodule update --init --recursive
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja check.tools
./ninja -f build.ninja all -j"$(nproc)"
```

构建、清理和查询构建目标时使用项目的 `./ninja`。根目录存在 `.dontclean` 时暂停这些操作，详见 [构建暂停标记说明](docs/BUILD_LOCK.md)。

### 在 QEMU 中启动

生成 `XJ380.img`，然后使用 QEMU 启动该镜像。

```bash
./ninja -f build.ninja vdisk
DEBUG=0 KVM=0 SUDO=0 ./ninja -f build.ninja justrun
```

示例使用软件模拟。当前用户可访问 `/dev/kvm` 时，可设置 `KVM=1` 使用硬件加速。

## 镜像与安装

| Ninja 目标 | 用途 |
| --- | --- |
| `run` | 打包默认磁盘镜像并启动 QEMU。 |
| `complete` | 打包完整系统，默认输出 `XJ380.img`。 |
| `run-complete` | 打包完整系统并启动 QEMU。 |
| `installer.iso` | 生成用于全新安装的 `XJ380-installer.iso`。 |
| `vmdk` | 将完整系统打包为 `XJ380.vmdk`，可用于 VMware。 |
| `usb.img` | 生成可保存用户数据的启动 U 盘镜像 `XJ380-USB.img`，详见 [持久化 U 盘系统](docs/USB_BOOT.md)。 |

完整 ext4 系统与默认安装 ISO 的 Wine 依赖可用 `./ninja -f build.ninja wine-fetch` 提前缓存。首次打包会下载缺失的锁定依赖，详见 [Wine x64](docs/WINE.md)。

打包时可用 `VDISK_IMAGE` 指定镜像路径，用 `VDISK_FS=FAT32` 生成全 FAT32 镜像。

```bash
VDISK_FS=FAT32 VDISK_IMAGE=out/XJ380-fat32.img ./ninja -f build.ninja vdisk
VDISK_IMAGE=out/XJ380-fat32.img DEBUG=0 KVM=0 SUDO=0 ./ninja -f build.ninja justrun
```

磁盘容量默认按打包内容计算，可用 `VDISK_SIZE_MIB` 指定整盘容量。在 ext4 布局下，可用 `VDISK_ESP_MIB` 指定 EFI 系统分区容量。全 FAT32 镜像的引导和系统文件共用一个分区，可用 `VDISK_FAT_MIB` 指定其容量。

更新 ext4 镜像的内核时应重新打包整盘，以同步引导分区和根分区。详见 [ext4 支持与镜像参数](docs/EXT4.md)。

## 源码目录

| 目录 | 内容 |
| --- | --- |
| `boot/` | UEFI 引导程序。 |
| `OpenXJ380/`、`kernel/`、`driver/` | 内核、驱动和各子系统的实现。 |
| `graphics/`、`font/`、`kmod/` | 图形、字体和可加载内核模块。 |
| `user/`、`user/xapi/` | 用户态应用和 XAPI 运行库。 |
| `tools/`、`Bf/`、`resources/` | 构建工具、镜像暂存文件和系统资源。 |

## 使用文档

- 桌面、输入法和应用的键盘操作见 [快捷键与键盘操作](docs/KEYBOARD_SHORTCUTS.md)。
- 原生系统级配置使用 `/config`，配置指南随镜像安装为 `/config/README.md`。详见 [配置目录说明](docs/CONFIG.md)。
- 兼容性测试和演示可使用独立镜像，详见 [Linux QQ](docs/QQ.md)、[HMCL](integration/hmcl/README.md) 和 [嵌套 QEMU](docs/QEMU.md)。

## 参与贡献

欢迎通过 Issue 提交问题和建议。报告问题时，请附上系统版本、实机或虚拟机环境、复现步骤和相关日志。代码改动请在独立分支上开发，并通过 Pull Request 提交评审，附上构建与测试结果。

更新系统版本时，请同步修改 `kernel/build_settings.h` 和 `tools/stage_image_base.sh`。

## 许可证

本仓库中的 XJ380 原创代码采用 [Apache License 2.0（Apache-2.0）](LICENSE) 授权。

第三方代码、资源和 Git 子模块遵循各自的许可证及版权声明。相关归属请查阅各组件随附的文件和 [第三方声明](THIRD_PARTY_NOTICES.md)。
