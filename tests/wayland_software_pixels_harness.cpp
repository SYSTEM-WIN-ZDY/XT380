// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

static unsigned allocations;
static bool fail_allocation;
static void *live;

static void *allocate_pixels(size_t bytes)
{
    assert(!live); // Growing the shared buffer must not require two frames at once.
    ++allocations;
    if (fail_allocation) return nullptr;
    return live = malloc(bytes);
}

static void release_pixels(void *data)
{
    assert(data == live);
    free(data);
    live = nullptr;
}

#define malloc allocate_pixels
#define free release_pixels
#include "../user/wayland/software_pixels.h"
#undef free
#undef malloc

static void compare(native_wayland::SoftwarePixels &scratch, unsigned width, unsigned height,
                    unsigned columns, unsigned rows, unsigned scale, bool cropped, unsigned format)
{
    xjwayland::Frame frame{};
    frame.width = (columns + (cropped ? 3 : 0)) * scale;
    frame.height = (rows + (cropped ? 2 : 0)) * scale;
    frame.format = format;
    frame.scale = scale;
    frame.stride = frame.width * 4;
    frame.x = frame.y = cropped ? 1 : 0;
    frame.content_width = columns;
    frame.content_height = rows;
    // The unaligned source also checks that an odd-width tail never reads
    // through the exact end of the source allocation.
    std::vector<uint8_t> source(1 + frame.height * frame.stride);
    for (size_t i = 0; i < source.size(); ++i) source[i] = uint8_t(i * 37 + allocations);
    const uint8_t *input = source.data() + 1;
    frame.pixels = input;
    std::vector<uint8_t> expected(size_t(width) * height * 4);
    for (unsigned y = 0; y < rows && y < height; ++y)
        for (unsigned x = 0; x < columns && x < width; ++x)
        {
            const uint8_t *pixel = input + (y + frame.y) * scale * frame.stride + (x + frame.x) * scale * 4;
            uint8_t *target = expected.data() + (size_t(y) * width + x) * 4;
            target[0] = pixel[2];
            target[1] = pixel[1];
            target[2] = pixel[0];
            target[3] = 255;
        }
    uint8_t *result = scratch.convert(frame, input, width, height);
    assert(result && !memcmp(result, expected.data(), expected.size()));
    scratch.finish();
}

int main()
{
    native_wayland::SoftwarePixels scratch;
    compare(scratch, 960, 640, 960, 640, 1, false, 1);
    for (unsigned format : {0u, 1u})
        for (unsigned scale : {1u, 2u, 3u})
            for (unsigned width : {1u, 3u, 7u, 8u, 9u, 16u, 31u, 65u})
            {
                compare(scratch, width, 9, width, 9, scale, false, format);
                compare(scratch, width, 9, width + 2, 12, scale, true, format);
                compare(scratch, width + 2, 11, width, 9, scale, true, format);
                compare(scratch, width, 11, width, 9, scale, false, format);
            }
    assert(allocations == 1 && live);
    xjwayland::Frame frame{};
    frame.width = frame.height = frame.content_width = frame.content_height = frame.scale = 1;
    frame.stride = 4;
    const uint8_t snapshot[4] = {0x12, 0x34, 0x56, 0x78};
    fail_allocation = true;
    assert(!scratch.convert(frame, snapshot, 1920, 1080));
    assert(!live && allocations == 2);
    fail_allocation = false;
    // A fallback capture has null frame.pixels and supplies an independent snapshot.
    const uint8_t *pixels = scratch.convert(frame, snapshot, 2048, 2048);
    assert(pixels && pixels[0] == 0x56 && pixels[1] == 0x34 && pixels[2] == 0x12 && pixels[3] == 255);
    assert(!pixels[4] && !pixels[native_wayland::SoftwarePixels::retained_limit - 1]);
    scratch.finish();
    assert(live && allocations == 3);
    assert(scratch.convert(frame, snapshot, 2049, 2048));
    scratch.finish();
    assert(!live && allocations == 4);
    assert(scratch.convert(frame, snapshot, 1, 1));
    scratch.reset();
    scratch.reset();
    assert(!live && allocations == 5);
}
