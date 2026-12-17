# 共享 XAPI 动态链接 demo

这是用户态动态链接的第二个验收里程碑。`main.c` 和 `library.c` 都通过
`DT_NEEDED` 使用同一个 `libxapi.so.1`，调用现有 XAPI 的 libc/POSIX 实现。
主程序使用共享 XAPI CRT，编译为 PIC 后链接成 PIE。

在主仓库中构建并安装：

```sh
./ninja shared_xapi
./ninja vdisk
```

| 系统内路径 | 用途 |
| --- | --- |
| `/user/xapi-demo.elf` | 调试程序 |
| `/user/libxapi-demo.so.1` | 通过 `$ORIGIN` 查找的伴随库 |
| `/system/lib/libxapi.so.1` | 共享 XAPI 运行库 |
| `/system/lib/ld-xj380-x86_64.so.1` | ELF 动态加载器 |

在 XJ380 终端中运行：

```sh
/user/xapi-demo.elf
/user/xapi-demo.elf /user/xapi.log
/user/xapi-demo.elf /user/xapi-exit.log exit
/user/xapi-demo.elf /user/xapi-raw.log raw
```

可选的结果文件还用于验证真实文件描述符的读写和定位。输出同时发送到标准
输出和串口。成功结果包括：

```text
[PASS] argv / envp / preinit / constructor
[PASS] shared errno / environ / POSIX errors
[PASS] cross-library malloc / realloc / free
[PASS] process-private runtime pid=...
XAPI_DEMO PASS
XAPI_DEMO MAIN_FINI
XAPI_DEMO LIB_FINI
```

正常 `return` 退出码为 0，显式 `exit` 为 23，二者均按主程序、伴随库的顺序
析构且各调用一次。`raw` 分支调用 `_exit(24)`，跳过析构，日志中应没有 `FINI`。
两个同时运行的进程应各自通过堆、环境、`errno` 和库私有数据的检查。

查看链接结果：

```sh
readelf -dW out/xapi-demo.elf out/libxapi-demo.so.1 out/libxapi.so.1
readelf -rW out/xapi-demo.elf out/libxapi-demo.so.1
```

主程序和伴随库均应依赖 `libxapi.so.1`。运行库本身无其他 `DT_NEEDED`，二进制
不应包含 COPY 或文本重定位。使用 `-fPIC` 编译动态应用和库，避免复制 `errno`
等全局变量。动态应用使用 `out/rtld/xapi_crt0.S.o` 和 `out/rtld/abi_note.S.o`，
链接 `/system/lib/ld-xj380-x86_64.so.1` 解释器；构建示例见共享 Ninja helper。

本阶段的共享库包含既有基础 libc/POSIX、权限及 GUI 系统调用封装，具体源文件
列表在 `OpenXJ380/tools/native_rtld.py`。网络/TLS、媒体库和完整 C++ 运行时仍有
各自的构建与依赖要求；`dlopen`、TLS、延迟绑定和线程级 `errno` 留待后续阶段。

自动验收：

```sh
python3 -m unittest discover -s tests -p test_shared_xapi.py
python3 tests/run_native_rtld_qemu.py --shared-xapi
```

QEMU 运行在独立的 FAT 镜像副本上，核验并发实例、空参数、带自定义环境的 exec、
三种退出路径、缺少运行库的 127 退出码，以及失败 exec 保留旧映像。
