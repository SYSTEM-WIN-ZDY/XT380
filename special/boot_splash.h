// 版权所有©XINGJI Studios 2017-2026 保留所有权利。
#pragma once

#include <efi/fbc.h>

class BootSplash {
  public:
    static constexpr uint64_t FrameNs = 33333333ULL;
    static constexpr uint64_t CycleNs = 1600000000ULL;

    bool start(const FrameBufferConfig &config, int text_y, const uint8_t *font, uint64_t now_ns)
    {
        if (!config.frame_buffer || !font || config.horizontal_resolution < TextWidth ||
            config.pixels_per_scan_line < config.horizontal_resolution || text_y < 0 ||
            uint64_t(text_y) + 16 > config.vertical_resolution ||
            (config.pixel_format != kRGBR && config.pixel_format != kBGRR))
            return false;

        framebuffer = config;
        glyphs      = font;
        x           = (config.horizontal_resolution - TextWidth) / 2;
        y           = text_y;
        started_ns  = now_ns;
        __atomic_store_n(&last_frame, ~0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&state, Ready, __ATOMIC_RELEASE);
        poll(now_ns);
        return true;
    }

    void poll(uint64_t now_ns)
    {
        if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != Ready || now_ns < started_ns) return;
        uint64_t elapsed  = now_ns - started_ns;
        uint64_t frame    = elapsed / FrameNs;
        uint64_t previous = __atomic_load_n(&last_frame, __ATOMIC_RELAXED);
        if (previous != ~0ULL && frame <= previous) return;

        unsigned expected = Ready;
        if (!__atomic_compare_exchange_n(&state, &expected, Painting, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return;

        // Another CPU may have painted while this caller was claiming state.
        previous = __atomic_load_n(&last_frame, __ATOMIC_RELAXED);
        if (previous != ~0ULL && frame <= previous)
        {
            __atomic_store_n(&state, Ready, __ATOMIC_RELEASE);
            return;
        }

        // Recolor only the fixed ASCII glyphs; keep the logo/background intact.
        // This bootstrap path never enters the allocator, font renderer or GUI.
        for (unsigned index = 0; index < sizeof(Text) - 1; ++index)
        {
            uint8_t        gray  = shade(index, elapsed);
            const uint8_t *glyph = glyphs + uint8_t(Text[index]) * 16;
            for (unsigned row = 0; row < 16; ++row)
            {
                volatile uint8_t *pixel = framebuffer.frame_buffer +
                                          (uint64_t(y + row) * framebuffer.pixels_per_scan_line + x + index * 8) * 4;
                for (unsigned column = 0; column < 8; ++column, pixel += 4)
                {
                    if (!(glyph[row] & (0x80U >> column))) continue;
                    // Grayscale uses the same byte order for RGBR and BGRR.
                    pixel[0] = pixel[1] = pixel[2] = gray;
                }
            }
        }
        __asm__ volatile("sfence" ::: "memory");
        __atomic_store_n(&last_frame, frame, __ATOMIC_RELAXED);
        __atomic_store_n(&state, Ready, __ATOMIC_RELEASE);
    }

    void stop()
    {
        // The caller unpublishes boot_poll_hook first. A stale callback must
        // fail its Ready -> Painting claim before the display can be handed on.
        for (;;)
        {
            unsigned expected = Ready;
            if (__atomic_compare_exchange_n(&state, &expected, Stopped, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
                expected == Stopped)
                return;
            __asm__ volatile("pause" ::: "memory");
        }
    }

  private:
    enum : unsigned
    {
        Stopped,
        Ready,
        Painting
    };

    static constexpr char     Text[]    = "Starting...";
    static constexpr unsigned TextWidth = (sizeof(Text) - 1) * 8;

    static uint8_t shade(unsigned index, uint64_t elapsed)
    {
        // A soft, three-character half-width highlight travels left to right.
        // Fixed-point smoothstep gives each letter a gradual gray fade without
        // floating point or an abrupt jump when the band wraps off the text.
        constexpr int radius   = 3 * 256;
        int           center   = int((elapsed % CycleNs) * ((sizeof(Text) - 1 + 6) * 256) / CycleNs) - radius;
        int           distance = int(index * 256) - center;
        if (distance < 0) distance = -distance;
        if (distance >= radius) return 0x78;
        unsigned t    = unsigned(radius - distance) * 256 / radius;
        unsigned fade = t * t * (3 * 256 - 2 * t) / (256 * 256);
        return uint8_t(0x78 + (0xe8 - 0x78) * fade / 256);
    }

    FrameBufferConfig framebuffer = {};
    const uint8_t    *glyphs      = nullptr;
    unsigned          x           = 0;
    unsigned          y           = 0;
    uint64_t          started_ns  = 0;
    uint64_t          last_frame  = 0;
    unsigned          state       = Stopped;
};
