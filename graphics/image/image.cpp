#include <graphics/accel2d.h>
#include <graphics/window/paint.h>
#include <proto.hpp>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_THREAD_LOCALS
#include "./stbi.h"
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "./stbir.h"

#include <fs/vfs/vfs.h>
#include <mutex.h>
#include <graphics/task_dock.h>

// The active graphics module selects the font TU's integer LCD blend.
// The coverage mode retains its exact rounding, including the second alpha factor.

/**
 * @brief 显示图片（并进行混色）
 *
 * @param sht 图层信息结构
 * @param ct_sheet 图层编号
 * @param x 放置位置
 * @param y 放置位置
 * @param ow 目标宽度
 * @param oh 目标高度
 * @param path 路径
 */
/*
 * Image decoding and resizing use stb's process-global decoder state, so the
 * operations still need serialization.  This must be a sleeping/yielding
 * mutex, however: decoding a full-screen image can take hundreds of
 * milliseconds under QEMU.  A spin lock disables interrupts for the whole
 * decode and makes every other CPU spin with interrupts disabled as well,
 * which looks like a machine-wide hang.
 */
static mutex_t PPlk = {SPIN_INIT, MUTEX_UNLOCKED, NULL, NULL, 0, false};

struct image_decode_guard
{
    bool locked;

    image_decode_guard() : locked(mutex_lock_recoverable(&PPlk) == 0) {}

    ~image_decode_guard()
    {
        if (locked) mutex_unlock(&PPlk);
    }
};

void abort_image_decode_for_process(pcb_t process)
{
    if (mutex_abort_for_process(&PPlk, process))
    {
        try_write_serial_fmt("graphics: recovered image decode lock for process %s pid=%u\n", process->name,
                             (unsigned)process->pid);
    }
}

// A bounded task-bar thumbnail is decoded once from bytes already read with
// the requesting application's rights. The decoder thread never reopens paths.
bool decode_task_dock_icon(const uint8_t *encoded, size_t length, SHEET_BUFFER *pixels)
{
    if (!encoded || !pixels || !length || length > 2 * 1024 * 1024) return false;
    image_decode_guard guard;
    if (!guard.locked) return false;
    int width, height, channels;
    if (!stbi_info_from_memory(encoded, (int)length, &width, &height, &channels) ||
        width <= 0 || height <= 0 || width > 2048 || height > 2048)
        return false;
    stbi_uc *source = stbi_load_from_memory(encoded, (int)length, &width, &height, &channels, 4);
    if (!source) return false;
    bool resized = stbir_resize_uint8(source, width, height, 0, (uint8_t *)pixels, 64, 64, 0, 4) != 0;
    stbi_image_free(source);
    return resized;
}

uint8_t *decode_picture_blend(char *path, int width, int height)
{
    // The stb resizer uses signed strides and row offsets.
    if (width <= 0 || height <= 0 || uint64_t(width) * height > __INT_MAX__ / sizeof(SHEET_BUFFER))
        return nullptr;
    const size_t bytes = size_t(width) * height * sizeof(SHEET_BUFFER);

    image_decode_guard guard;
    if (!guard.locked) return nullptr;
    vfs_node_t file = vfs_open(path);
    if (!file)
    {
        try_write_serial_fmt("PrintPic: cannot open '%s'\n", path);
        return nullptr;
    }
    const size_t length = file->size;
    if (!length || length > __INT_MAX__)
    {
        vfs_close(file);
        return nullptr;
    }
    auto *encoded = static_cast<uint8_t *>(malloc(length));
    if (!encoded)
    {
        try_write_serial_fmt("PrintPic: failed to allocate %u bytes for '%s'\n", unsigned(length), path);
        vfs_close(file);
        return nullptr;
    }
    const size_t read = vfs_read(file, encoded, 0, length);
    vfs_close(file);
    if (read != length)
    {
        try_write_serial_fmt("PrintPicture_blend: read failed for '%s' (%u bytes)\n", path, unsigned(length));
        free(encoded);
        return nullptr;
    }
    int source_width, source_height, channels;
    stbi_uc *decoded = stbi_load_from_memory(encoded, int(length), &source_width, &source_height, &channels, 4);
    free(encoded);
    if (!decoded)
    {
        try_write_serial_fmt("PrintPicture_blend: decode failed for '%s' (%u bytes)\n", path, unsigned(length));
        try_write_serial_fmt("STBI Failure Reason: %s\n", stbi_failure_reason());
        return nullptr;
    }
    auto *pixels = static_cast<uint8_t *>(malloc(bytes));
    if (pixels && !stbir_resize_uint8(decoded, source_width, source_height, 0, pixels, width, height, 0, 4))
    {
        free(pixels);
        pixels = nullptr;
    }
    stbi_image_free(decoded);
    return pixels;
}

void PrintPicture_blend(SHEET_INFO *sht, SHEET *csheet, int x, int y, int ow, int oh, char *path)
{
    auto *pixels = decode_picture_blend(path, ow, oh);
    if (!pixels) return;
    G2DSurfaceView target{}, source{};
    if (csheet && g2d_view_init_packed(&target, csheet->buffer, csheet->width, csheet->height,
                                      G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK &&
        g2d_view_init_packed(&source, pixels, ow, oh, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK)
    {
        const G2DRect area{0, 0, uint32_t(ow), uint32_t(oh)};
        if (!window_paint_image(csheet, x, y, source, area, G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_COVERAGE))
            g2d_composite(&target, x, y, &source, &area, G2D_BLEND_LEGACY_COVERAGE);
    }
    free(pixels);
}

/**
 * @brief 显示图片
 *
 * @param sht 图层信息结构
 * @param ct_sheet 图层编号
 * @param x 放置位置
 * @param y 放置位置
 * @param ow 目标宽度
 * @param oh 目标高度
 * @param path 路径
 */
void PrintPicture(SHEET_INFO *sht, SHEET *csheet, int x, int y, int ow, int oh, char *path)
{
    image_decode_guard guard;
    if (!guard.locked) return;
    int        w, h, bpp;
    vfs_node_t v = vfs_open(path);
    if (!v)
    {
        try_write_serial_fmt("PrintPicture: cannot open '%s'\n", path);
        return;
    }
    unsigned char *bf = (unsigned char *)malloc(v->size);
    if (!bf)
    {
        try_write_serial_fmt("PrintPicture: failed to allocate %u bytes for '%s'\n", (unsigned)v->size, path);
        vfs_close(v);
        return;
    }
    if (vfs_read(v, (uint8_t *)bf, 0, v->size) != v->size)
    {
        try_write_serial_fmt("PrintPicture: read failed for '%s' (%u bytes)\n", path, (unsigned)v->size);
        free(bf);
        vfs_close(v);
        return;
    }
    stbi_uc *b = stbi_load_from_memory(bf, v->size, &w, &h, &bpp, 4);
    free(bf);
    if (!b)
    {
        try_write_serial_fmt("PrintPic_PNG: decode failed for '%s' (%u bytes)\n", path, (unsigned)v->size);
        vfs_close(v);
        return;
    }
    uint8_t *b1 = (uint8_t *)malloc(ow * oh * 4);
    if (!b1)
    {
        try_write_serial_fmt("PrintPic: output buffer allocate failed (%u bytes) for '%s' (ow=%d,oh=%d)\n",
                             (unsigned)(ow * oh * 4), path, ow, oh);
        stbi_image_free(b);
        vfs_close(v);
        return;
    }
    stbir_resize_uint8(b, w, h, 0, b1, ow, oh, 0, 4);
    SHEET_BUFFER *buff = (SHEET_BUFFER *)b1;

    G2DSurfaceView target = {}, source = {};
    if (csheet && g2d_view_init_packed(&target, csheet->buffer, csheet->width, csheet->height,
                                      G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK &&
        g2d_view_init_packed(&source, buff, (uint32_t)ow, (uint32_t)oh,
                             G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK)
    {
        G2DRect area = {0, 0, (uint32_t)ow, (uint32_t)oh};
        if (!window_paint_image(csheet, x, y, source, area, G2D_OP_BLIT, G2D_COPY_RGBA))
            g2d_blit(&target, x, y, &source, &area, G2D_COPY_RGBA, 0);
    }
    free(b1);
    stbi_image_free(b);
    vfs_close(v);
}

bool LoadPicture(SHEET_BUFFER *buffer, int ow, int oh, char *path)
{
    image_decode_guard guard;
    if (!guard.locked) return false;
    int        w, h, bpp;
    vfs_node_t v = vfs_open(path);
    if (!v)
    {
        try_write_serial_fmt("LoadPicture: cannot open '%s'\n", path);
        return false;
    }
    unsigned char *bf = (unsigned char *)malloc(v->size);
    if (!bf)
    {
        try_write_serial_fmt("LoadPicture: failed to allocate %u bytes for '%s'\n", (unsigned)v->size, path);
        vfs_close(v);
        return false;
    }
    if (vfs_read(v, (uint8_t *)bf, 0, v->size) != v->size)
    {
        try_write_serial_fmt("LoadPicture: read failed for '%s' (%u bytes)\n", path, (unsigned)v->size);
        free(bf);
        vfs_close(v);
        return false;
    }
    stbi_uc *b = stbi_load_from_memory(bf, v->size, &w, &h, &bpp, 4);
    free(bf);
    if (!b)
    {
        try_write_serial_fmt("LoadPicture: decode failed for '%s' (%u bytes)\n", path, (unsigned)v->size);
        vfs_close(v);
        return false;
    }
    // The viewer caches native-resolution RGBA; preserve those pixels exactly
    // and avoid running a resampling pass when no scaling is requested.
    int ok = 1;
    if (w == ow && h == oh) memcpy(buffer, b, (size_t)w * h * 4);
    else ok = stbir_resize_uint8(b, w, h, 0, (uint8_t *)(buffer), ow, oh, 0, 4);
    stbi_image_free(b);
    vfs_close(v);
    return ok != 0;
}

void LoadPictureOgM(SHEET_BUFFER **buffer, char *path)
{
    image_decode_guard guard;
    if (!guard.locked) return;
    int        w, h, bpp;
    vfs_node_t v = vfs_open(path);
    if (!v)
    {
        try_write_serial_fmt("LoadPictureOgM: cannot open '%s'\n", path);
        return;
    }
    unsigned char *bf = (unsigned char *)malloc(v->size);
    if (!bf)
    {
        try_write_serial_fmt("LoadPictureOgM: failed to allocate %u bytes for '%s'\n", (unsigned)v->size, path);
        vfs_close(v);
        return;
    }
    if (vfs_read(v, (uint8_t *)bf, 0, v->size) != v->size)
    {
        try_write_serial_fmt("LoadPictureOgM: read failed for '%s' (%u bytes)\n", path, (unsigned)v->size);
        free(bf);
        vfs_close(v);
        return;
    }
    stbi_uc *b = stbi_load_from_memory(bf, v->size, &w, &h, &bpp, 4);
    if (!b)
    {
        try_write_serial_fmt("LoadPictureOgM: decode failed for '%s' (%u bytes)\n", path, (unsigned)v->size);
        free(bf);
        vfs_close(v);
        return;
    }
    *buffer = (SHEET_BUFFER *)malloc((size_t)w * h * 4);
    if (!*buffer)
    {
        try_write_serial_fmt("LoadPictureOgM: output buffer alloc failed (%u bytes) for '%s'\n",
                             (unsigned)((size_t)w * h * 4), path);
        stbi_image_free(b);
        free(bf);
        vfs_close(v);
        return;
    }
    stbir_resize_uint8(b, w, h, 0, (uint8_t *)(*buffer), w, h, 0, 4);
    stbi_image_free(b);
    free(bf);
    vfs_close(v);
}

void GetPictureSize(int *w, int *h, char *path)
{
    if (w == NULL || h == NULL) return;
    *w = 0;
    *h = 0;
    if (path == NULL) return;

    image_decode_guard guard;
    if (!guard.locked) return;
    vfs_node_t v = vfs_open(path);
    if (!v)
    {
        try_write_serial_fmt("GetPictureSize: cannot open '%s'\n", path);
        return;
    }
    if (v->size == 0 || v->size > 0x7fffffff)
    {
        vfs_close(v);
        return;
    }
    unsigned char *bf = (unsigned char *)malloc(v->size);
    if (!bf)
    {
        try_write_serial_fmt("GetPictureSize: failed to allocate %u bytes for '%s'\n", (unsigned)v->size, path);
        vfs_close(v);
        return;
    }
    if (vfs_read(v, (uint8_t *)bf, 0, v->size) == v->size)
    {
        // Query the header without allocating/decompressing the full image.
        // Applications can reject unreasonable dimensions before decoding.
        int width = 0, height = 0, components = 0;
        if (stbi_info_from_memory(bf, (int)v->size, &width, &height, &components) && width > 0 && height > 0)
        {
            *w = width;
            *h = height;
        }
    }
    else { try_write_serial_fmt("GetPictureSize: read failed for '%s' (%u bytes)\n", path, (unsigned)v->size); }
    free(bf);
    vfs_close(v);
}
