# 用户态动态链接调试 demo

源码位于仓库 `user/rtld_demo/`：`main.c` 是 PIE 主程序，`library.c` 是独立共享库。
程序使用原生动态 CRT，经过 `PT_INTERP` 启动 `ld-xj380`，再加载共享库。

在仓库根目录构建：

```sh
./ninja rtld_demo
./ninja vdisk
```

`rtld_demo` 只构建程序和共享库；`vdisk` 重建镜像。镜像和安装器暂存会安装以下文件：

| 系统内路径 | 用途 |
| --- | --- |
| `/user/rtld-demo.elf` | 可直接运行的动态 PIE demo |
| `/user/librtld-demo.so.1` | 通过 `RUNPATH=$ORIGIN` 查找的共享库 |
| `/user/README-rtld-demo.md` | 本说明 |
| `/system/lib/ld-xj380-x86_64.so.1` | 用户态动态加载器 |

在 XJ380 终端中运行：

```sh
/user/rtld-demo.elf
/user/rtld-demo.elf /user/rtld-demo.log
```

输出同时送到标准输出和串口。可选参数将主程序检查及析构结果另外保存到文件。
正常运行会显示 PID、主程序地址、共享库函数和数据地址，并依次输出：

```text
[PASS] constructor and BSS
[PASS] RELATIVE / GLOB_DAT / 64 relocations
[PASS] JUMP_SLOT: demo_add(1) = 56
[PASS] undefined weak symbol = NULL
[PASS] process-private data across scheduling
RTLD_USER_DEMO PASS
RTLD_USER_DEMO FINI
```

`FINI` 表示动态 CRT 已调用共享库析构函数；完整成功的退出状态为 0。
构造函数还会在进入 main 前输出 `RTLD_USER_DEMO CTOR`，因此该行不会写入稍后才打开的结果文件。
启动两个实例时，每个实例应保持自己的库数据值，均输出 PASS。

调试时可查看 ELF 元数据：

```sh
readelf -lW out/rtld-demo.elf
readelf -dW out/rtld-demo.elf
readelf -rW out/rtld-demo.elf out/librtld-demo.so.1
```

预期解释器是 `/system/lib/ld-xj380-x86_64.so.1`，NEEDED 为 `librtld-demo.so.1`，
RUNPATH 为 `$ORIGIN`。共享库放在 `/user` 而非系统库目录，用来核验按主程序位置查找依赖。
缺少共享库时，加载器应输出 `cannot open library` 并以 127 退出。

自动验收使用临时镜像，不修改原始 `XJ380.img`：

```sh
python3 tests/run_native_rtld_qemu.py --user-demo
```
