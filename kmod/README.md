# XJ380 product modules

`graphics/` builds `out/graphics.sys` for XJ380's graphics and windowing layer.
The `gpu/` submodule builds `out/gpu.sys` with the device backends that
`graphics.sys` loads as a dependency.

Common modules live in [`OpenXJ380/kmod`](../OpenXJ380/kmod/README.md):
`e1000`, `rtl8139`, `virtio-net`, `netserver`, and `xhci`. Their sources, compiler
rules, link order, and image artifact list are owned by
`OpenXJ380/tools/kernel_modules.py`. The parent generator selects its own
`kmod/gpu` checkout and skips the provider's GPU build entry. Both checkouts
pin the same GPU repository and revision.

From the XJ380 repository root:

```sh
git submodule update --init --recursive
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja kmods
```

Run `./kmod/gpu/build.sh` to build only `out/gpu.sys`. The script accepts Ninja
options such as `-j4`.

Artifacts keep their `out/*.sys` names and are installed into `/system/mod`.
`BUILTIN_XHCI=1` (default) links the shared xHCI sources into the kernel and omits
`xhci.sys` from the image. Use `BUILTIN_XHCI=0` consistently for graph generation,
building, and image staging to load xHCI as a module. Both configurations build
an xHCI module artifact from separate PIC objects.

Keep mandatory kernel code in the provider's `kernel/`, built-in hardware
drivers in its `driver/`, and common loadable drivers in its `kmod/`.
The existing sound drivers remain built in; this migration does not split them.
