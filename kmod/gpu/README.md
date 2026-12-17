# XJ380m-gpu

XJ380 和 OpenXJ380 共用的 GPU 驱动模块，编译产物为 `gpu.sys`。

## 编译

在 XJ380 或 OpenXJ380 的仓库根目录运行以下命令。编译使用宿主项目的工具链和内核头文件。

```sh
git submodule update --init --recursive
./kmod/gpu/build.sh
```

编译完成后，模块位于宿主仓库的 `out/gpu.sys`。

## 许可证

[Apache License 2.0](LICENSE)
