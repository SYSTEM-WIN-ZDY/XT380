// XJ380 software presentation shared by the Wayland and Xwayland adapters.
#pragma once

#include <stdlib.h>
#include <string.h>
#include "../../OpenXJ380/user/wayland/server.h"

namespace native_wayland
{
// Present runs synchronously on the service thread. WriteBufferA snapshots
// the bytes before it returns, so all clients and windows share one scratch
// allocation. This is never the retained wl_buffer or GPU capture.
class SoftwarePixels
{
  public:
    static constexpr size_t retained_limit = 16 * 1024 * 1024;

    void reset()
    {
        free(data_);
        data_ = nullptr;
        capacity_ = 0;
    }

    void finish()
    {
        // Larger native windows still work, without pinning their high-water
        // mark for the remaining lifetime of a shared desktop service.
        if (capacity_ > retained_limit) reset();
    }

    // Both source geometry and native dimensions are clipped and bounded
    // before entry. Fill even the uncovered area on every resize so another
    // window's pixels can never escape through a reused allocation.
    uint8_t *convert(const xjwayland::Frame &frame, const uint8_t *source, uint32_t width, uint32_t height)
    {
        const size_t pitch = size_t(width) * 4;
        const size_t bytes = pitch * height;
        if (bytes > capacity_)
        {
            reset();
            data_ = static_cast<uint8_t *>(malloc(bytes));
            if (!data_) return nullptr;
            capacity_ = bytes;
        }

        const uint32_t columns = uint32_t(frame.content_width) < width ? uint32_t(frame.content_width) : width;
        const uint32_t rows = uint32_t(frame.content_height) < height ? uint32_t(frame.content_height) : height;
        const size_t step = size_t(frame.scale) * 4;
        const size_t stride = size_t(frame.scale) * frame.stride;
        source += size_t(frame.y) * stride + size_t(frame.x) * step;
        if (frame.scale == 1 && columns == width && frame.stride == pitch)
            convert_packed(data_, source, size_t(columns) * rows);
        else
        {
            for (uint32_t y = 0; y < rows; ++y)
            {
                const uint8_t *row = source + size_t(y) * stride;
                uint8_t *output = data_ + size_t(y) * pitch;
                if (frame.scale == 1)
                    convert_packed(output, row, columns);
                else
                    for (uint32_t x = 0; x < columns; ++x)
                        convert_pixel(output + size_t(x) * 4, row + size_t(x) * step);
                if (columns < width) memset(output + columns * 4, 0, (width - columns) * 4);
            }
        }
        if (rows < height) memset(data_ + rows * pitch, 0, (height - rows) * pitch);
        return data_;
    }

  private:
    uint8_t *data_ = nullptr;
    size_t capacity_ = 0;

    static void convert_pixel(uint8_t *output, const uint8_t *source)
    {
        // ARGB8888 and XRGB8888 are BGRA/BGRX in memory. Premultiplied
        // channels over black stay unchanged. Native RGBA is always opaque.
        uint32_t pixel;
        __builtin_memcpy(&pixel, source, sizeof(pixel));
        pixel = (__builtin_bswap32(pixel) >> 8) | 0xff000000u;
        __builtin_memcpy(output, &pixel, sizeof(pixel));
    }

    static void convert_packed(uint8_t *__restrict output, const uint8_t *__restrict source, size_t count)
    {
        // Constant stride lets the compiler vectorize the unscaled path,
        // including crops with unaligned starts and odd-width tails.
        for (size_t i = 0; i < count; ++i)
            convert_pixel(output + i * 4, source + i * 4);
    }
};
} // namespace native_wayland
