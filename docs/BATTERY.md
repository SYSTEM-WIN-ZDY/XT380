# ACPI 电池与顶栏显示

电池驱动复用 OpenXJ380 已接入的 uACPI 和 EC 后端。驱动属于公共内核，
Dock 的图标和布局属于 XJ380 产品用户界面。

## 设备与电量

- 枚举硬件 ID 或兼容 ID 为 `PNP0C0A` 的设备，不依赖 `BAT0` 等固定路径。
- 检查 `_STA` 的设备在位位和电池在位位，支持空插槽及电池移除、重新出现。
- 优先读取 `_BIX`，缺失或数据无效时尝试 `_BIF`；动态状态来自 `_BST`。
- 支持信息包中的整数及延迟解析的 AML 名称路径，检查长度、类型和未知值。
- 百分比为 `floor(剩余容量 × 100 / 最近满充容量)`，限制在 0–100。
  分母使用最近满充容量，避免电池老化后使用设计容量导致满电不足 100%。
- 多电池按能量汇总。mWh 转为 uWh，mAh 使用设计电压换算为 uWh，
  再计算总剩余能量与总满充能量的比例。单块电池不需要电压换算。
- 分母为零、未知容量、无法换算的多电池、超出 DWORD 的字段、容量和溢出、
  不完整信息包等情况均报告读数无效，不生成假的 0%。最多采样 16 个电池设备；
  超出该数量时报告读数无效。

## 采样与生命周期

命名空间和 EC 完成初始化后，在 BSP 上创建 `acpi-battery` 工作线程。
线程每 10 秒补采，收到 ACPI `Notify(0x80)` 或 `Notify(0x81)` 后提前重采。
通知回调只设置待更新标记，查询由独立线程执行，通知检查间隔为 250 ms。
已有 SCI/EC 事件通道继续提供通知，通知缺失时仍会定时补采。

缓存锁只保护固定大小状态的复制，AML 查询、等待和日志输出均在锁外。
用户读取状态文件和 Dock 绘制不会执行固件方法。读数超过 30 秒未更新，
或固件已经报告致命错误时，缓存被标为无效。无法读取 `_STA` 时，
此前确认在位的电池保留为“存在、读数未知”。

准备 S5 前，先停止电池采样、等待在途查询结束并注销通知回调，
然后执行既有 `_PTS(5)` 和关机流程。排空失败时保留既有的失败处理，
不会绕过正在执行的固件查询直接切换电源状态。

## 只读接口

`/proc/power_supply` 权限为 `0444`，返回一个有版本号的文本快照，例如：

```text
version=1
state=ready
present=1
valid=1
capacity_percent=55
charging=0
discharging=1
battery_count=1
updated_ns=123456789000
```

`state` 为 `unavailable`、`absent`、`unknown` 或 `ready`。
`capacity_percent` 在 `valid=0` 时为 `-1`，在有效时为 0–100。
`battery_count` 为本次成功确认在位的电池数量，`updated_ns` 使用内核单调时钟。
每次读取从缓存复制状态；文本较小，调用方应一次读取完整内容。
该文件为 XJ380 原生接口。

## Dock

图标顺序为“电池、CPU、内存、网络、时间”，右侧既有图标锚定位置保持稳定。
电池图标总宽 24、高 12 像素，含右侧正极，电量从左向右填充：

| 百分比 | 颜色 |
| --- | --- |
| 大于 20 | 绿色 `#4CAF50` |
| 大于 10、小于等于 20 | 橙色 `#FF9800` |
| 小于等于 10 | 红色 `#F44336` |

0% 使用红色轮廓；未知读数使用灰色轮廓和问号。
没有在位电池时隐藏图标并回收宽度；电池出现或移除时重绘顶栏以清除旧布局。
电池独立于 CPU/内存的 `show_hardware_usage` 设置，点击它不会打开网络设置。

## 验证

```bash
python3 -m unittest discover -s tests -p test_acpi.py -v
python3 -m unittest discover -s tests -p test_battery.py -v
python3 -m unittest discover -s tests -p test_procfs_lifetime.py -v
python3 -m unittest discover -s tests -p test_power.py -v
./ninja -f build.ninja all
```

ACPI 集成测试使用实际 uACPI、生产电池/EC 驱动及受控 AML，覆盖通知、
动态更新、方法兼容、容量单位、错误值、移除、过期状态和在途查询排空。
Dock 测试执行生产解析、布局与绘制函数，并使用 ASan/UBSan 检查边界。

`tests/run_power_qemu.py --battery-percent 55` 可在临时磁盘副本上注入电池 SSDT，
检查实际顶栏像素、正常登录、重复启动计算器和菜单关机。
`--battery-percent 20`、`10`、`0` 分别覆盖橙色、低电红色和空电红框，
`--battery-percent -1` 验证空电池插槽。
`--force-acpi` 可同时验证 ACPI 关机路径；`--image` 可指定独立测试镜像。
模拟设备测试与真实笔记本的固件、EC、电源插拔验证应分别记录。
