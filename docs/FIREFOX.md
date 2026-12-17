# 在 XJ380 桌面运行 Firefox ESR

这个本地测试镜像包含 Mozilla 发布的 Linux x86_64 简体中文 Firefox 153.9.0esr。
Firefox 独立运行，沿用用户自己的配置目录。桌面保留原有的“浏览器”快捷方式。
常规 `all`、`vdisk`、安装盘和发布镜像不包含 Firefox。

## 构建和启动

在仓库根目录、子模块和常规构建环境就绪后执行以下命令。首次下载需要联网。
打包还需要现有 ext4 镜像工具、zstd、dpkg-deb 和 GTK 3 开发头文件
（Debian/Ubuntu 上的 `libgtk-3-dev` 和 `pkg-config`），运行需要 QEMU 和 OVMF。
新版独立镜像包含 [XJ380 的 GTK 3 输入法模块](INPUT_METHOD.md#linux-图形程序)。

```sh
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja firefox-fetch
./ninja -f build.ninja firefox -j8
```

只打包时运行 `./ninja -f build.ninja firefox-image -j8`。
默认输出在 `out/firefox/XJ380-firefox.img`，旁边的 `.firefox.json` 记录输入和关键系统组件的哈希。
同一构建会复用原盘并保留个人配置。输入变化或发现未托管的旧盘时，指定新的
`FIREFOX_IMAGE=out/firefox/second.img`。禁止使用根目录的 `XJ380.img`。

1. 在来宾中正常创建用户并登录，双击桌面的 Firefox。系统询问应用文件权限时按需授权。
2. 首次启动会显示 Mozilla 的欢迎界面，由使用者自行阅读并选择。启动可能需要一段时间。
3. 首个页面是 `file:///apps/firefox-tests/index.html`。检查中文、画布和“切换风景”按钮。
   桌面已经初始化的账号也可以从文件管理器打开 `/apps/Firefox.desktop`。

QEMU 默认提供 4 个虚拟 CPU、7168 MiB 内存，优先使用 KVM，无 KVM 时使用 TCG。
可设置 `FIREFOX_CPUS`、`FIREFOX_MEMORY_MIB`、`FIREFOX_ACCEL=auto|kvm|tcg`、
`FIREFOX_DISPLAY` 和 `FIREFOX_QEMU`。默认 `FIREFOX_NETWORK=none`，来宾没有网卡。
需要网络时可显式启用 QEMU 用户网络和 e1000 网卡，未配置主机端口转发。

```sh
FIREFOX_NETWORK=user ./ninja -f build.ninja firefox -j8
```

这是兼容性测试环境。公网 HTTPS、音视频、中文输入法、图形加速及沙箱完整性仍需单独验证。
使用测试账号和非敏感数据。

## 启动和兼容路径

桌面首次登录时从 `/system/resources/shortcuts/Firefox.jlo` 建立快捷方式。
`/apps/Firefox.desktop` 经 `linux-gui.elf` 准备独立用户会话，通过
`MOZ_ENABLE_WAYLAND=0` 选择 GTK 的 X11 后端。沿用 [X11 桌面集成](X11.md) 中的
Xwayland 和 `x11.elf`，由 XJ380 桌面管理顶层窗口。没有另起 Linux 桌面。

- Linux exec 在新地址空间提交前为主栈登记 `[stack]`，glibc 能通过
  `/proc/self/maps` 查到主线程的栈边界。初始栈与数据段分开计费。
- x86-64 Linux `arch_prctl` 支持设置和读取 GS 基址。线程切换保存用户 GS，
  fork 和 clone 继承它，exec 清零。只有中断被屏蔽的系统调用汇编入口和返回代码使用 CPU 本地 GS。
- 内核支持逐线程 seccomp 过滤。当前没有完整的 TSYNC，带标志的过滤器安装和探测返回
  `EINVAL`，Firefox 自行选择逐线程安装方式。启动项没有关闭沙箱。
- Firefox 专用的 `/etc/fonts/firefox.conf` 指向 `/usr/share/fonts/xj380`。
  其中的字体是 XJ380 自带字体的硬链接。这样网页内容进程能在标准目录读取字体，无需扩大沙箱权限。
- 安装包、构建号和 [Mozilla 校验值](https://archive.mozilla.org/pub/firefox/releases/153.9.0esr/SHA256SUMS)
  固定在 `tools/firefox_runtime.lock.json`。打包时核对归档哈希、应用身份、依赖库及合并后的运行库。
  保留原始应用文件，含可选的 `libonnxruntime.so`。该文件的运行时搜索路径无法静态确定，
  只核对归档和文件哈希，未验证本地机器学习功能。
- 程序及许可信息分别见 `/apps/firefox`、`about:license` 和
  `/system/licenses/firefox-acceptance/MANIFEST.json`。这个集成仅供本地测试。
  分发前须另行审查[官方分发政策](https://www.mozilla.org/en-US/foundation/trademarks/distribution-policy/)及依赖许可证。

## 验证

下面的测试要求输出目录尚不存在。QEMU 测试复制已生成的镜像，在副本中创建测试账号，
用普通登录界面和桌面快捷方式启动浏览器。断言检查真实进程、原生窗口和连续两帧的 Canvas 颜色。
测试不会点击 Firefox 的首次使用确认按钮。

```sh
PYTHONPATH=.:tests python3 -m unittest test_firefox_runtime test_firefox_kernel test_epf_tls_kernel test_vscode_target
python3 tests/run_firefox_qemu.py --output out/firefox/test-local
python3 tests/run_firefox_qemu.py --http --output out/firefox/test-http
```

`--http` 在副本的用户目录中另建测试快捷方式，使用隔离的 e1000 用户网络，
只转发测试页请求给本机回环地址上的临时服务。检查 `request.log` 中的浏览器标识及最终画面。
测试失败时查看输出目录中的截图、`serial.log` 和 `qemu.log`。
手动启动的串口日志保存在镜像旁边，应用标准错误日志在来宾
`$HOME/.xj380-linux-gui/application-*.log`。
