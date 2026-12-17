# AMD Vega10 原生 GPU 启动与像素自检

Vega10 的开发配置覆盖 RX Vega（`1002:687f`）、Radeon Pro WX 9100（`1002:6861`）、
Radeon Vega Frontier Edition（`1002:6863`）和 Radeon Pro WX 8200（`1002:6868`）。
设备共存时优先选单张 RX Vega。仅有工作站卡时，要求枚举到唯一匹配的设备。
每张卡都使用自身的 PCI ID 核对 VBIOS，再验证其显存窗口、签名微码与扫描缓冲。
[AMD 的 Vega10 PCI 表](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/amd/amdgpu/amdgpu_drv.c#L1913-L1928)
· [libdrm 的产品名称](https://android.googlesource.com/platform/external/libdrm/+/refs/heads/android13-mainline-permission-release/data/amdgpu.ids#209)

开发配置 `vega10-probe` 建立 PSP 3.1 的 GPCOM 队列和 SDMA 4.0 队列。
驱动从板载 ATOM ROM 读取固件显存预留，核对 PCI 地址、显存窗口和 VMID 0，
并避开 GOP 及各 DCE 扫描面。PSP 使用私有显存中的命令页加载签名微码。
每批 SDMA 命令在末尾写入一个完成标记。自检分两批执行矩形填充、带行距的位图拷贝和
整面读回，检查 1,024 个位置的源、目标和读回结果，包括行尾。

板载 ROM 读不到有效镜像时，驱动先核对已初始化的线性显存映射，再从 BAR0 起始位置读取
固件留下的 VBIOS 副本，其范围须避开显示缓冲和光标。两种来源均校验当前设备的 PCI ID
和 ATOM 表范围，并将固件及驱动预留区排除在 GPU 工作区外。采用显存副本时记录 `vbios-vram-shadow`。
[AMD 的显存 VBIOS 读取路径（MIT）](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/amd/amdgpu/amdgpu_bios.c#L79-L119)

## MEC 计算队列

`vega10-mec` 启动 PSP，通过固件协议装入 RLC 和 MEC1 微码与队列跳转表，然后在 VMID 0
发布计算队列。队列、参数、指令和测试像素均位于设备显存。已启用的 RLC 沿用现有固件。
探测前检查各计算队列的占用状态。

每批包含矩形填充、四种位图拷贝和六种混色或合成规则，通过一次 BAR2 doorbell 提交。
同一常驻表面内的混色也能入批，前提是裁切后的源和目标字节范围互不重叠，检查时计入行跨度。
有依赖的命令通过缓存写回及完成信号在设备侧排序。每批完成后检查最后的信号和队列读指针，
再对照生产 CPU 渲染器比较整块显存，包括行尾、源像素和未覆盖区域。两批分别使用 RGBA
与 BGRA 目标，重复写入同一目标内存，合计验证 2,048 个位置。

两个开发配置都在固件启动画面释放后开始探测，桌面通过现有 GOP 输出。完成后停用各自的队列。
遇到设备超时会保留仍可能被设备访问的队列及显存。发布给 PSP 的区域在本次启动内保留。

## G2D 桌面与显示输出

开发配置 `vega10` 由后台任务完成计算自检，再由桌面显示线程准备显示缓冲并注册
G2D ABI 3。登记前复核输出绑定，绘制与出屏一次公布。DCE 更新待锁存或执行器暂忙时，
由固件路径继续更新画面。显示缓冲准备失败时，桌面线程停用
尚未登记的 MEC 队列。成功接管后，保留 MEC 队列和显存表面供桌面矩形、位图、混色及
合成使用。驱动在 CPU 可见显存窗口内按 4 MiB 对齐选取最大的连续空闲区，最多 136 MiB。
其中 8 MiB 用于命令和固件，剩余显存用作跨帧表面缓存。窗口较小时，候选区域须容纳按页对齐
的场景、带叠层的输出及一个全屏源。选址避开 GOP、活动 DCE 扫描面、硬件光标和固件预留。

G2D 最多将 128 条绘制命令合为一次设备提交。上传沿用表面版本和损伤区，在多个
不相邻的小区域变化时分别上传。

同卡输出使用 DCE 扫描面。驱动核对 GOP 所在的 BAR0 区间、VMID 0 映射、DCE 已锁存地址、
行距、尺寸和像素格式。扫描面、光标和 GPU 私有工作区之间的冲突会在提交前检查。
MEC 把一个帧的损伤区合批复制到 DCE 当前扫描的线性帧缓冲区，保留固件的显示模式和时序。
GPU 完成标记与队列读指针均到达后才确认输出。首次设备输出还对照常驻源纹理与固件
帧缓冲区的 RGB 样本。扫描面变化、像素抽样不符或队列超时走现有显示恢复流程。
同卡 DCE 入场检查被拒绝时，MEC 可以向已经核对地址和行距的同卡 GOP 缓冲区直接复制损伤区。
GOP 在另一张显卡上或同卡设备复制也无法建立时，显示回调经 CPU 可见的显存窗口复制损伤区。

启动时 DCE 等待扫描地址锁存，显示线程保留通过自检的 MEC 队列，锁存后重新选择输出再
登记绘制。DCE 和同卡 GOP 两条路径都核对扫描面、硬件光标与私有显存的范围。运行中的
锁存等待会保留尚未出屏的损伤，地址稳定后一批提交。 [AMD DCE 锁存状态实现（MIT）](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/amd/display/dc/dce/dce_mem_input.c#L764-L774)
同一 GOP 缓冲区移到另一个 DCE 头时，只要已锁存地址、范围和布局仍符合检查，原 MEC
队列和显存表面可以继续使用。

### 运行时重新接管

曾通过像素自检并启用的 Vega10 出错后，先等 MEC 完成标记、读指针及队列停止确认，再释放旧的
常驻表面。桌面经 GOP 显示完整软件帧后，后台任务复核 PCI、原私有显存区的地址与大小、PSP 停止应答及
sOS 标记，随后使用原有设备显存重建 MEC 队列。PSP 的 TMR 和已加载微码在同一次启动中保留。
两批像素自检通过后才重新登记绘制和显示。设备复制首帧要再次通过抽样核对。

通过已接管的 GOP 做软件出屏时，每次复制前复核绑定。若绑定暂时无法确认，保留上次显示的
内容，等恢复后从软件画布补送完整帧。等绑定期间也会推迟下一次 MEC 重启尝试。

注册短暂忙碌时会复用已通过的自检。登记期限从私有自检完成后开始，超时则进入既有的
退役流程。较早内核沿用分开登记的方式。队列仍在执行、绑定改变、PSP 状态丢失，或新一轮像素自检
失败时，保留相应的回退和资源保护流程。在 Linux 的 AMD 实现中，停止 PSP 命令队列和解除 TMR
是两项分别执行的操作。XJ380 的重建采用现有队列和显存代码。
[PSP 队列停止](https://codebrowser.dev/linux/linux/drivers/gpu/drm/amd/amdgpu/psp_v3_1.c.html#250)
· [TMR 解除](https://codebrowser.dev/linux/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_psp.c.html#945)

## 固件

从 linux-firmware 标签 `20241110` 取得固件，放入候选系统的 `/system/firmware/amdgpu/`。

| 配置 | 固件文件 |
| --- | --- |
| `vega10-probe` | `vega10_sos.bin`、`vega10_sdma.bin`、`vega10_sdma1.bin` |
| `vega10-mec` | `vega10_sos.bin`、`vega10_mec.bin`、`vega10_rlc.bin` |
| `vega10` | `vega10_sos.bin`、`vega10_mec.bin`、`vega10_rlc.bin` |

驱动校验长度、封装和文件 SHA-256，再写入 GPU。二进制按 AMD 的独立许可分发。
寄存器和命令布局的 MIT 出处见 `kmod/gpu/amd/NOTICE`。

## 诊断

在 `/config/graphics/backend.conf` 写入所选配置，下次启动生效。
`serial-current.log` 和 `graphics-current.log` 会记录匹配设备上的执行阶段。
`stage=sdma-readback status=0 detail=0x400` 与
`completed_batches=2 verified_words=1024` 同时出现，表示 SDMA 完成了两批自检。
停用队列的状态另由 `sdma-park-ring` 和 `psp-park-ring` 记录。
`stage=mec-readback status=0 detail=0x800` 与
`completed_batches=2 verified_words=2048` 同时出现，表示 MEC 两批像素结果均通过比较。
`mec-park` 记录队列停止结果。队列读指针和完成信号都满足时才能回收提交。
桌面启用时还会记录 `stage=driver-register status=0`。
`stage=vram-resident-mib` 的 `detail` 是可用于表面缓存的 MiB 数，以十六进制输出。
`stage=vram-workspace status=-3` 的 `detail` 是选址时最长安全空闲区的 MiB 数。
`stage=dce-gop-bound status=0` 中的 `detail` 是匹配扫描头的位掩码。
`display-register mode=dce status=0` 表示选用同卡输出，`mode=gop` 表示通过 GOP 复制。
设备复制使用 `transfer=mec`，首帧通过抽样后记录 `first-present` 及 `samples` 数量。

宿主测试检查实际固件样本、显存冲突、命令回卷、超时后的迟到完成和读回错误。
计算测试解析生产代码写出的 PM4 命令，校验指令、参数、批次排序及像素读回。复编检查使用
Clang 18 的 gfx900 目标。生产 G2D 模型覆盖跨帧显存复用、局部上传和局部屏幕输出，
也检查了 DCE 在扫描面变更期间暂缓提交，以及 GPU 停止确认前继续保留资源。
128 MiB BAR 模型分别验证 DCE 与同卡 GOP 输出，包括跨帧复用、局部上传和原位重启。
真实 Vega10 的固件响应、像素结果与性能须在实体卡上验证。

```sh
XJ380_VEGA10_FIRMWARE_DIR=/path/to/linux-firmware/amdgpu \
    python3 -m unittest discover -s tests -p test_vega10.py
python3 tools/gen_vega10_pixels.py --check
```
