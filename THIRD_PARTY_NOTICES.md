# Third-Party Notices

This repository contains third-party source code and headers that remain under
their respective upstream licenses. Binary distributions should reproduce the
required notices for components that require attribution in documentation or
other shipped materials.

## Included third-party components

- `OpenXJ380/kmod/netserver/lwip`
  - Upstream: lwIP TCP/IP stack
  - License style: BSD-like redistribution notice carried in individual files
  - Distribution note: binary redistribution must reproduce the upstream notice
    and disclaimer in documentation and/or other accompanying materials; the
    exact compiled subset is indexed in `OpenXJ380/licenses/lwip-notice-full.txt`
    and staged into `/system/licenses/third-party/lwip/`

- `driver/fs/fatfs`
  - Upstream: FatFs by ChaN
  - License style: permissive source/binary redistribution notice in file
    headers

- `graphics/image/stbi.h`
  - Upstream: `stb_image`
  - License style: MIT or public domain, as embedded in the file

- `graphics/image/stbir.h`
  - Upstream: `stb_image_resize`
  - License style: MIT or public domain, as embedded in the file

- `include/dr_mp3.h`
  - Upstream: `dr_mp3`
  - License style: public domain or MIT-0, as embedded in the file

- `include/elf.h`
  - Upstream: GNU C Library `elf.h`
  - License style: LGPL-2.1-or-later, as embedded in the file
  - Distribution note: ship the corresponding LGPL notice text with products
    that redistribute this header or binaries built from it

- `third_party/litehtml`
  - Upstream: litehtml
  - License style: BSD-3-Clause
  - See: `third_party/litehtml/LICENSE`

- `third_party/mbedtls-src`
  - Upstream: Mbed TLS
  - License style: Apache-2.0 OR GPL-2.0-or-later
  - Project intent: consume Mbed TLS under Apache-2.0
  - See: `third_party/mbedtls-src/LICENSE`

- `liballoc-x86_64.a`
  - Source origin: downloaded by `Makefile` from the `plos-clan/liballoc`
    release URL
  - Compliance note: keep the upstream source and license text available when
    distributing builds that include this archive

## Locally rewritten code

The following files were rewritten in-tree to remove ambiguous inherited
provenance and are intended to be treated as project-local implementations:

- `include/dma.h`
- `driver/dma.cpp`
- `OpenXJ380/kmod/netserver/arch/sys_arch.cpp`
- `OpenXJ380/kmod/netserver/arch/utils.cpp`

## Native ext4 BSD design references

The native ext4 cache/block-I/O/journal design review consults three lwext4
files bearing BSD-3-Clause notices. No lwext4 implementation code or library is
copied, translated or linked. The observed upstream copyrights, conditions and
disclaimer are retained in `driver/fs/ext4/LWEXT4_BSD_NOTICE.txt` in OpenXJ380;
`driver/fs/ext4/REFERENCES.json` records the consulted views and retrieval limits.
Both are distributed under `/system/licenses/native-ext4`. The native source
remains Apache-2.0; upstream GPL extent/xattr implementations remain excluded.

## Graphics GPU protocol definitions

The product GPU code in `kmod/gpu` is an original implementation of the
VirtIO GPU, VirGL, VMware SVGA and Intel Haswell/Skylake protocols. Its
interface/numeric definitions
reference the BSD-licensed Linux VirtIO GPU UAPI header, MIT-licensed VirGL
protocol headers, the MIT option of VMware's GPL-2.0 OR MIT interface headers,
and Intel's MIT-licensed register/PCI ID interface headers;
their complete notices are retained in `kmod/gpu/NOTICE` and installed
as `/system/licenses/graphics-gpu/NOTICE`. No GPL driver implementation is copied
or linked. `docs/GRAPHICS_GPU.md` records the protocol sources and implementation
boundary.
