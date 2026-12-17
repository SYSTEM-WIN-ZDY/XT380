# super_pi

`super_pi` 启动后立即用单线程整数算法计算圆周率，默认计算小数点后 16,000 位，无需参数。
要修改位数，修改 `super_pi.c` 中的 `PI_DECIMAL_DIGITS` 并重新编译。计算量随位数近似平方增长。

程序结束时输出一行结果。`digits` 是小数位数，`elapsed_us` 是计算阶段经过的微秒数，包含进程被调度切出的时间。`pi` 最多显示前 48 位小数，`fnv1a64` 校验整数位和全部小数位组成的数字串。默认位数的校验值为 `7645435e761792bd`。

以下构建命令均在仓库根目录执行。

## XJ380

只编译此程序时，可将 `vdisk` 换成 `out/super_pi.elf`。

```sh
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja vdisk
```

启动新镜像，在原生终端运行 `super_pi`。完整路径为 `/apps/super_pi/super_pi.elf`。

## Linux

```sh
mkdir -p out
cc -std=c11 -O2 user/super_pi/super_pi.c -o out/super_pi
./out/super_pi
```

## Windows

使用 MinGW-w64 编译。也可以在 Linux 或 WSL 下用 `x86_64-w64-mingw32-gcc` 交叉编译。

```powershell
New-Item -ItemType Directory -Force out | Out-Null
gcc -std=c11 -O2 user/super_pi/super_pi.c -o out/super_pi.exe
.\out\super_pi.exe
```

## 调度测试

在同一环境中先测空闲时的单实例耗时，再从多个终端同时启动实例并比较各自的 `elapsed_us`。
当实例数超过可用逻辑 CPU 数时，这些计算进程会竞争 CPU。每次运行应得到同一个校验值。

在 XJ380 的 Busyterm 中，可以后台启动多个实例并分别保存结果。

```sh
/apps/super_pi/super_pi.elf > super-pi-1.txt &
/apps/super_pi/super_pi.elf > super-pi-2.txt &
wait
```
