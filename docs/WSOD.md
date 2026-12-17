# WSOD 故障处理

XJ380 在不可恢复的内核故障中接管 OpenXJ380 的两个可选弱钩子：
`process_wsod(error, regs)` 与 `process_wsod_without_regs(error)`。
产品白屏和报告在 `kernel/wsod/`；OpenXJ380 的异常捕获、多核停止和存储适配不依赖产品代码。

## 运行行为

首个故障 CPU 关闭全局调度门，保存原异常帧，并广播 NMI。其他 CPU 使用各自的
专用 NMI 栈保存现场后永久 `cli; hlt`；双重故障使用另一组专用栈。
不逐个执行进程退出、析构、关闭文件或释放内存。所有普通任务都不再恢复执行，
原来的 per-CPU 嵌套抢占深度和 `PROCESSOR_INFO` 汇编偏移保持原样。

产品代码直接写 GOP 帧缓冲，绘制白底、警告符号、实际错误代码和帮助网址。
字形来自仓库现有的 `font/ttf/XJ380B.ttf`，预先栅格化内嵌；崩溃时不使用
窗口合成、字体解析、动态内存分配或文件系统。可用主机 FreeType 重新生成字形：

```sh
python3 tools/generate_wsod_glyphs.py
```

## 报告与持久化

正常启动的准备线程创建 `/system/wsod/.pending`，完整分配 262656 字节，
同步后捕获每个数据扇区的位置，并准备故障写入资源。这个文件的打开引用永久保留，
准备期间仅原准备线程能写入，封存后所有 VFS 写入、截断、删除和重命名均被拒绝。
ext4 同 inode 的硬链接也受保护；目录不可因仍有子项而删除，挂载不能跨过保留引用卸载。
创建、映射或设备准备失败时不会启用磁盘捕获。

崩溃时的顺序为：所有 CPU 确认停止、显示白屏、序列化文本、使旧提交头无效并刷新、
写入正文并刷新、最后写入带长度及校验的提交头并刷新。FAT32 和原生 ext4 均支持文件映射；
AHCI SATA、NVMe 和传统 IDE 的 512 字节扇区设备使用有界轮询写入。DMA 缓冲在正常启动时
准备，故障路径不取得普通设备锁，不复用仍被硬件使用的命令或缓冲，不分配或释放内存。
IDE 遇到未完成的 PIO 数据阶段会拒绝写入；任何驱动的状态、几何或完成信息不可信时也拒绝。

**`.bdl` 在下一次正常启动时生成。** 这是故障模式无需进入可能损坏的文件系统的持久化方案：
白屏显示“已保存”表示 `.pending` 的提交和设备刷新已完成；下次启动校验通过后，
导出纯文本 `/system/wsod/SBYYYYMMDDhhmmss.bdl`，同步成功后才清除待恢复头。
此文件名使用故障时硬件 RTC 的年月日时分秒；报告注明时间来源，不猜测时区。
同秒已有文件时添加 `-001` 等后缀，绝不覆盖旧报告；RTC 不可用时使用全零时间。

报告包括错误代码、OS/内核版本、CPU 停止状态、各 CPU 的 PID/TID/进程与线程名、
异常帧中的所有通用寄存器及段寄存器、RIP/RSP/RFLAGS、错误码、CR0/CR2/CR3/CR4、
FS/GS/KERNEL_GS 基址、EFER、TR、原异常入口的 FXSAVE64 数据（x87/MMX/MXCSR/XMM），
以及故障 CPU 可安全读取的指令、栈和有限帧链。无寄存器入口明确标记原异常寄存器不可用。
调试寄存器不直接读取，以避免 DR7.GD 引发二次调试异常；AVX 扩展状态不在现有 FXSAVE64
异常入口的保存范围内。远程 CPU 的虚拟内存不会通过故障 CPU 的 CR3 读取。

近期串口日志使用固定 512 × 128 字节槽位，在生产者发布前独立记录。
记录过程不等待锁或队列；报告标明覆盖/丢弃数，未完成槽位跳过。
正文最多 256 KiB，达到容量会标记截断。

## 失败边界

根文件系统只读、尚未准备存储、空间不足、非受支持的设备几何、存储故障或部分 CPU
未确认停止时，仍显示白屏并通过有界紧急串口输出报告，屏幕明确显示保存失败。
不能承诺物理磁盘失效时仍可落盘。损坏或未完成的非空提交会保留原文件并禁止重新武装，
避免用新故障覆盖可能有价值的数据；应在离线备份后检查该文件。启动早期没有图形设备时
仅能使用串口。再次发生致命异常会直接停机，不递归执行报告处理。

原本可恢复的用户态缺页、Linux 同步信号和仅终止故障用户进程的路径不升级为系统 WSOD。

## 验证

构建使用项目包装入口。所有 QEMU 测试使用 `/tmp` 中的镜像副本，临时链接故障探针，
不在产品内核中留下故障开关，不修改原镜像。ext4 测试会更新两份内核及绑定校验记录。

```sh
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja all -j8
python3 -m unittest discover -s tests -p 'test_wsod*.py'
python3 tests/run_wsod_qemu.py --cases opcode no-regs page double
python3 tests/run_wsod_qemu.py --image /path/to/fat.img --cases early locked
python3 tests/run_wsod_qemu.py --image /path/to/fat.img --transport nvme --cases opcode
python3 tests/run_wsod_qemu.py --image /path/to/fat.img --transport ide --isolate-storage --cases opcode --timeout 240
# 在 OpenXJ380 目录生成独立构建图，再从项目入口构建：
(cd OpenXJ380 && python3 tools/gen_ninja.py --out build.ninja)
./ninja -C OpenXJ380 -f build.ninja all -j8
python3 tests/run_wsod_standalone_qemu.py
```

故障测试核对四核 `HLT=1` 和稳定 RIP、实际白屏截图、指定寄存器/CR2、日志哨兵、
提交校验以及重启后 `.bdl` 与原正文逐字节相等。正常 GUI 回归使用
`tests/run_i18n_gui_qemu.py`，覆盖注册、密码登录、15 个文件管理器与控制中心。

IDE 正向存储夹具通过 `--isolate-storage` 仅在副本中移除可选图形模块，确保普通字体读取
不会占用 PIO 数据阶段；白屏仍由实际产品内核绘制。这项验证不代表 IDE 的完整 GUI 回归。
真实 GUI 回归在正常 AHCI 镜像上执行，不替换应用或内核。另有恢复专项可验证同秒冲突及
损坏提交的保留：

```sh
python3 tests/run_wsod_recovery_qemu.py --image /path/to/fat.img
```

2026-11-16 验证完成：XJ380 和 OpenXJ380 的 `all`、两种文件系统的 `vdisk`、独立版
四核启动与停机、默认 ext4 镜像的六类故障、FAT 钩子路径、NVMe、空闲 IDE、报告恢复专项、
以及正常注册/登录/15 个文件管理器/控制中心。生成器回归 30 项中有两条既有启动画面
断言失败，使用修改前 `HEAD:special/main.cpp` 同样可复现；本次未更改这些断言。
