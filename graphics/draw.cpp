#define DRAW_CPP
#include <efi/efi.h>
#include <efi/fbc.h>
#include <graphics/GOP.hpp>
#include <graphics/sheet.h>
#include <graphics/accel2d.h>
#include <mm/alloc/alloc.h>
#include <proto.hpp>

EFI_GUID gEfiSimpleFileSystemProtocolGuid = {
    0x824e5c22, 0x6469, 0x1002, {0x81, 0x19, 0x20, 0xe1, 0xc0, 0x66, 0xe2, 0x3a}
};
EFI_GUID gEfiFileInfoGuid = {
    0x5c4e2f81, 0x7b4a, 0x4d03, {0xa3, 0x9f, 0x4d, 0x56, 0x9e, 0x1a, 0x3f, 0x78}
};
#define NULL 0
// auto operator new(size_t size, void *ptr) -> void *
// {
//     ptr = malloc(size);

//     return ptr;
// }

// auto operator new[](size_t size, void *ptr) -> void *
// {
//     ptr = malloc(size);

//     return ptr;
// }

// auto operator delete(void *ptr, size_t size) -> void
// {

//     free(ptr);
// }

// auto operator delete[](void *ptr, size_t size) -> void
// {

//     free(ptr);
// }

// auto operator delete(void *ptr) -> void
// {

//     free(ptr);
// }

void dot(const FrameBufferConfig &fbc, int x, int y, const PixelColor &c)
{
    // 边界检查
    if (x < 0 || x >= (int)fbc.horizontal_resolution || y < 0 || y >= (int)fbc.vertical_resolution)
        return;
    
    // 直接计算并写入，避免函数调用
    uint8_t *pixel = (uint8_t *)fbc.frame_buffer + (y * fbc.pixels_per_scan_line + x) * 4;
    
    if (fbc.pixel_format == PixelFormat::kRGBR) {
        pixel[0] = c.r;
        pixel[1] = c.g;
        pixel[2] = c.b;
    } else {
        pixel[0] = c.b;
        pixel[1] = c.g;
        pixel[2] = c.r;
    }
}

void rect(const FrameBufferConfig &fbc, int x1, int y1, int x2, int y2, const PixelColor &c)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > (int)fbc.horizontal_resolution) x2 = (int)fbc.horizontal_resolution;
    if (y2 > (int)fbc.vertical_resolution) y2 = (int)fbc.vertical_resolution;
    if (x1 >= x2 || y1 >= y2) return;

    G2DSurfaceDesc desc   = {fbc.horizontal_resolution, fbc.vertical_resolution, (uint64_t)fbc.pixels_per_scan_line * 4,
                           fbc.pixel_format == PixelFormat::kRGBR ? G2D_RGBA8888 : G2D_BGRA8888, G2D_ALPHA_OPAQUE};
    G2DSurfaceView target = {};
    if (g2d_surface_wrap(&target, &desc, fbc.frame_buffer, desc.stride_bytes * desc.height, G2D_ACCESS_WRITE) != G2D_OK)
        return;
    G2DRect area = {x1, y1, (uint32_t)(x2 - x1), (uint32_t)(y2 - y1)};
    // The old framebuffer fill wrote zero to its reserved fourth byte.
    g2d_fill_rect(&target, &area, {c.r, c.g, c.b, 0});
}
