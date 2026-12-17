// Exercise production sheet capture, managed queue and an independent pixel oracle.
#include <chrono>
#define main original_harness_main
#include "sheet_damage_harness.cpp"
#undef main

int main()
{
    manager_lock = &g_sheet_manager_lock;
    generation = &g_sheet_generation;
    constexpr unsigned W = 1920, H = 1080, N = 5;
    std::vector<SHEET_BUFFER> storage[N], canvas(W * H), peek(W * H, {69, 99, 137, 81});
    std::vector<uint8_t> signs(W * H);
    SHEET layers[N]{};
    const unsigned widths[N] = {W, 930, 760, 420, W};
    const unsigned heights[N] = {H, 680, 520, 620, H};
    const int xs[N] = {0, 100, 520, 1090, 0}, ys[N] = {0, 120, 320, 180, 0};
    for (unsigned i = 0; i < N; ++i)
    {
        const unsigned w = widths[i], h = heights[i];
        storage[i].resize(w * h);
        for (unsigned y = 0; y < h; ++y)
            for (unsigned x = 0; x < w; ++x)
                storage[i][y*w+x] = {uint8_t(13*i+x), uint8_t(19*i+y), uint8_t(x+y),
                    uint8_t(i==0 ? 255 : i==4 ? (y>H-56 ? 255 : 0) :
                    (x<8 || x>=w-8 || y<36 || y>=h-8 ? 123 : 255))};
        layers[i] = {i ? &layers[i-1] : nullptr, storage[i].data(), w, h,
                     uint32_t(i==0 || i==4 ? FixedSheetType : 1), xs[i], ys[i], i+1<N ? &layers[i+1] : nullptr, 0};
    }
    framebuffer.assign(W*H, {});
    FrameBufferConfig config{framebuffer.data(), W, PixelFormat::kRGBR};
    SHEET_INFO manager{layers, canvas.data(), W, H, {peek.data(), signs.data(), true}, &config, N};
    GraphicsDelayedDevice device;
    device.install(); device.complete = true;
    graphics_worker = native_copy_groups_policy = true; queue_worker = false;
    uint64_t total_us = 0;
    for (unsigned frame = 0; frame < 25; ++frame)
    {
        const int old_x = layers[2].bx;
        layers[2].bx = xs[2] + int(frame) * 7;
        ++g_sheet_generation;
        if (frame && frame % 7 == 0) storage[2][150*widths[2]+500].g ^= 77;
        // Cached views must observe nonzero-to-zero and zero-to-nonzero alpha.
        if (frame == 8 || frame == 16)
            for (unsigned y=0; y<heights[2]; ++y)
                for (unsigned x=0; x<widths[2]; ++x)
                    storage[2][y*widths[2]+x].a = frame==8 ? 0 :
                        uint8_t(x<8 || x>=widths[2]-8 || y<36 || y>=heights[2]-8 ? 123 : 255);
        const int left = frame ? old_x : 0, top = frame ? layers[2].by : 0;
        const int right = frame ? layers[2].bx+int(widths[2]) : W;
        const int bottom = frame ? layers[2].by+int(heights[2]) : H;
        auto before = g_managed_compositor.stats();
        const auto uploaded = bench_uploaded_bytes;
        const auto start = std::chrono::steady_clock::now();
        refresh_part_sheet(&manager,left,top,right,bottom);
        flush_sheet_damage_queue_now(&manager);
        unsigned turns = 0;
        while (g_sheet_frame.active && ++turns < 10000)
        {
            queue_worker=true; g2d_service(); queue_worker=false;
            flush_sheet_damage_queue_now(&manager);
        }
        assert(!g_sheet_frame.active && turns < 10000);
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count();
        total_us += us;
        for (int y=top; y<bottom; ++y) for (int x=left; x<right; ++x)
        {
            SHEET_BUFFER value{}; bool use_peek=false;
            auto blend=[&](SHEET_BUFFER s) {
                value.r=(s.r*s.a+value.r*(255-s.a))>>8;
                value.g=(s.g*s.a+value.g*(255-s.a))>>8;
                value.b=(s.b*s.a+value.b*(255-s.a))>>8;
            };
            for (const auto &l : layers)
            {
                int sx=x-l.bx,sy=y-l.by;
                if(sx<0 || sy<0 || sx>=int(l.width) || sy>=int(l.height))continue;
                auto s=static_cast<SHEET_BUFFER *>(l.buffer)[sy*l.width+sx];
                if(s.a==255){ value=s;use_peek=false; }
                else if(s.a){ blend(s);if(l.type!=FixedSheetType)use_peek=true; }
            }
            if(use_peek)blend(peek[y*W+x]);
            const auto actual=canvas[y*W+x];
            assert(!std::memcmp(&actual,&value,sizeof(value)));
        }
        auto after=g_managed_compositor.stats();
        std::printf("SCENE frame=%u cpu_us=%lld uploaded=%llu source_uploads=%llu unchanged=%llu commands=%llu turns=%u\n",
            frame,(long long)us,(unsigned long long)(bench_uploaded_bytes-uploaded),
            (unsigned long long)(after.uploads-before.uploads),(unsigned long long)(after.unchanged_sources-before.unchanged_sources),
            (unsigned long long)(after.gpu_commands-before.gpu_commands),turns);
    }
    std::printf("SCENE TOTAL cpu_us=%llu uploaded=%llu\n",(unsigned long long)total_us,(unsigned long long)bench_uploaded_bytes);
    queue_worker=true; assert(g_managed_compositor.close()==G2D_OK);device.remove();
}
