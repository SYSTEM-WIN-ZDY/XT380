// Normal XAPI app: retain GPU-only frames between ordinary keyboard requests.
#define main paint_checkpoint_probe_main
#include "graphics2d_probe.cpp"
#undef main

static unsigned          resident_requested, verify_requested, resident_frames;
static constexpr uint8_t resident_alphas[] = {0, 1, 10, 64, 127, 128, 254, 255};

static void resident_message(UINT64 type, UINT64 first, UINT64 value)
{
    message(type, first, value);
    if (type != MSG_CHAR) return;
    const unsigned key = value & 255;
    if (key == 'r') __atomic_store_n(&resident_requested, 1U, __ATOMIC_RELEASE);
    if (key == 'v') __atomic_store_n(&verify_requested, 1U, __ATOMIC_RELEASE);
    if (key == 'p') __atomic_store_n(&repaint, 1U, __ATOMIC_RELEASE);
}

static void resident_paint()
{
    UINT64 width = 0, height = 0;
    xapi_GetWindowSize(window, &width, &height);
    INT64 status = xapi_BeginPaint(window, width, height);
    if (status >= 0)
    {
        const HDLE surface = HDLE(status);
        if (!resident_frames)
        {
            xapi_DrawRect(surface, 0, 0, width - 1, height - 1, 0x223344ffU, true);
            for (unsigned i = 0; i < 8; ++i)
                xapi_DrawRect(surface, 8 + i * 16, 8, 23 + i * 16, 39, 0x648cb400U | resident_alphas[i], true);
        }
        else if (resident_frames == 1)
            xapi_DrawRect(surface, 160, 20, 319, 149, 0xbe461effU, true);
        else if (resident_frames == 2)
        {
            xapi_DrawRect(surface, 16, 60, 223, 169, 0x1f3d5bffU, true);
            XCOLORA rgba[16 * 8];
            XCOLOR  rgb[8 * 8];
            for (unsigned y = 0; y < 8; ++y)
                for (unsigned x = 0; x < 16; ++x)
                    rgba[y * 16 + x] = source_pixel(x, y);
            for (unsigned i = 0; i < 64; ++i)
                rgb[i] = {19, (UINT8)(i * 3), 201};
            xapi_WriteBufferA(surface, 48, 8, 16, 8, rgba);
            xapi_WriteBuffer(surface, 80, 8, 8, 8, rgb);
            xapi_DrawPNG(surface, 32, 80, 16, 8, (char *)"/system/resources/g2d-alpha.png");
        }
        else if (resident_frames == 3)
        {
            // Draw across the entire private client, but publish a 32x32 patch.
            // The source offsets and PNG blend cross its clipping edges.
            xapi_DrawRect(surface, 0, 0, width - 1, height - 1, 0x9f4f7f80U, true);
            XCOLORA rgba[48 * 48];
            XCOLOR  rgb[32 * 32];
            for (unsigned y = 0; y < 48; ++y)
                for (unsigned x = 0; x < 48; ++x)
                    rgba[y * 48 + x] = source_pixel(x, y);
            for (unsigned i = 0; i < 32 * 32; ++i)
                rgb[i] = {37, (UINT8)(i * 5), 151};
            xapi_WriteBufferA(surface, 170, 98, 48, 48, rgba);
            xapi_WriteBuffer(surface, 188, 110, 32, 32, rgb);
            xapi_DrawPNG(surface, 172, 112, 16, 8, (char *)"/system/resources/g2d-alpha.png");
            xapi_DrawRect(surface, 196, 120, 203, 127, 0x4678aaffU, true);
            // The patch clips one entire edge and both reversed lines.
            xapi_DrawRect(surface, 174, 110, 194, 134, 0x2ec85abdU, false);
            xapi_DrawLine(surface, 220, 136, 181, 136, 0x78a412ffU);
            xapi_DrawLine(surface, 208, 145, 208, 125, 0x1e74cb79U);
        }
        else
            // A retained 16x12 update must not download the whole old image
            // because it falls below the first-frame device threshold.
            xapi_DrawRect(surface, 250, 160, 265, 171, 0x11d255ffU, true);
        // Warm frames publish full client damage while changing only part of
        // it. Their unchanged pixels must come from the previous device image.
        // This normal window has the existing 12/27 server-frame origin.
        // RefreshWindow would select only this frame's modified bounds.
        if (resident_frames < 3)
            xapi_RefreshPartWindow(surface, 12, 27, 12 + width, 27 + height);
        else if (resident_frames == 3)
            xapi_RefreshPartWindow(surface, 12 + 180, 27 + 108, 12 + 212, 27 + 140);
        else
            xapi_RefreshWindow(surface);
        status = xapi_EndPaint(window, surface);
    }
    if (!status) ++resident_frames;
    char report[192];
    snprintf(report, sizeof(report),
             "G2D_PAINT_RESIDENT {\"sequence\":%u,\"status\":%lld,\"width\":%llu,\"height\":%llu}\n", resident_frames,
             (long long)status, (unsigned long long)width, (unsigned long long)height);
    xapi_OutputSerial(report);
}

static void verify_resident()
{
    static XCOLORA pixels[320 * 180];
    memset(pixels, 0xcd, sizeof(pixels));
    xapi_ReadBufferA(window, 0, 0, 320, 180, (XCOLOR *)pixels);
    unsigned mismatches = 0;
    for (unsigned y = 0; y < 180; ++y)
        for (unsigned x = 0; x < 320; ++x)
        {
            XCOLORA expected{34, 51, 68, 255};
            if (x >= 8 && x < 136 && y >= 8 && y < 40) expected = {100, 140, 180, resident_alphas[(x - 8) / 16]};
            if (x >= 160 && y >= 20 && y < 150) expected = {190, 70, 30, 255};
            if (x >= 16 && x < 224 && y >= 60 && y < 170) expected = {31, 61, 91, 255};
            if (x >= 48 && x < 64 && y >= 8 && y < 16) expected = source_pixel(x - 48, y - 8);
            if (x >= 80 && x < 88 && y >= 8 && y < 16) expected = {19, (UINT8)(((y - 8) * 8 + x - 80) * 3), 201, 255};
            // Filtered PNG values are covered by the complete CPU/GPU display
            // comparison, independently of this unfiltered byte oracle.
            if (x >= 32 && x < 48 && y >= 80 && y < 88) continue;
            if (x >= 180 && x < 212 && y >= 108 && y < 140)
            {
                expected = source_pixel(x - 170, y - 98);
                if (x >= 188 && y >= 110) expected = {37, (UINT8)(((y - 110) * 32 + x - 188) * 5), 151, 255};
                if (x < 188 && y >= 112 && y < 120) continue;
                if (x >= 196 && x < 204 && y >= 120 && y < 128) expected = {70, 120, 170, 255};
                if (x <= 194 && (y == 110 || y == 134 || (x == 194 && y > 110 && y < 134)))
                    expected = {46, 200, 90, 189};
                if (x >= 181 && y == 136) expected = {120, 164, 18, 255};
                if (x == 208 && y >= 125) expected = {30, 116, 203, 121};
            }
            if (x >= 250 && x < 266 && y >= 160 && y < 172) expected = {17, 210, 85, 255};
            if (memcmp(&expected, pixels + y * 320 + x, sizeof(expected))) ++mismatches;
        }
    char report[128];
    snprintf(report, sizeof(report),
             "G2D_PAINT_RESIDENT_VERIFY {\"sequence\":%u,\"mismatches\":%u,\"checked_pixels\":57408}\n",
             resident_frames, mismatches);
    xapi_OutputSerial(report);
}

extern "C" int main(int, char **, char **)
{
    XWINDOW description = {420, 260, (char *)"G2D Render Regression", XWIN_NORMAL | XWIN_SUPPORT_RESIZEABLE};
    xapi_CreateWindow(&window, &description);
    if (!window) return 1;
    SetMsgPrcor(window, resident_message);
    while (true)
    {
        if (__atomic_exchange_n(&repaint, 0U, __ATOMIC_ACQ_REL) && !paint())
            __atomic_store_n(&repaint, 1U, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&resident_requested, 0U, __ATOMIC_ACQ_REL)) resident_paint();
        if (__atomic_exchange_n(&verify_requested, 0U, __ATOMIC_ACQ_REL)) verify_resident();
        if (__atomic_exchange_n(&capture, 0U, __ATOMIC_ACQ_REL)) screenshot();
        xapi_Sleep(30);
    }
}
