# PRODUCT KMOD KNOWLEDGE BASE

## OVERVIEW
`graphics/` is the XJ380 product graphics/windowing module. All common drivers
and networking modules live in `OpenXJ380/kmod/`; do not restore duplicate copies
here. Modules produce `.sys` artifacts and are staged under `/system/mod`.

## WHERE TO LOOK
- Product module sources: `kmod/graphics/graphics.cpp`, `graphics/`, `font/`.
- Product graph: `tools/gen_ninja.py`, `collect_graphics_module_sources()`.
- Common graph and artifact list: `OpenXJ380/tools/kernel_modules.py`.
- Loader and ABI: `OpenXJ380/kernel/dlinker.cpp`, `OpenXJ380/include/dlinker.h`.
- Image staging: `tools/ninja_build.py`.

## CONVENTIONS
- Module entry is `dlmain`; compile as freestanding PIC with hidden visibility.
- Keep GUI dependencies in the product; common modules use provider ABI headers.
- Use the shared provider graph for common sources, flags, and link order.
- Sound-driver modularization is outside this migration.

## VERIFY
From the parent root, run `python3 tools/gen_ninja.py --out build.ninja` and
`./ninja -f build.ninja kmods`. Follow `docs/BUILD_LOCK.md` and respect `.dontclean`.
