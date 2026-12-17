#include <x3api.h>

// A normal XAPI application, launched by the ordinary desktop in an owned test image.
static HDLE     window;
static unsigned repaint = 1, capture;
static unsigned frames;
static XCOLORA  expected[128 * 48], actual[128 * 48];

static XCOLORA source_pixel(unsigned x, unsigned y)
{
    const unsigned char alpha[] = {0, 1, 10, 11, 64, 128, 254, 255};
    return {(UINT8)(40 + x * 9), (UINT8)(50 + y * 11), (UINT8)(180 - x * 5), alpha[x % 8]};
}

static XCOLORA old_blend(XCOLORA source, XCOLORA destination)
{
    unsigned alpha = (source.Alpha * source.Alpha + 127) / 255;
    if (!alpha) return destination;
    if (alpha == 255) return source;
    unsigned inverse = 255 - alpha;
    unsigned output  = alpha + (destination.Alpha * inverse + 127) / 255;
    return {
        (UINT8)((source.Red * alpha + destination.Red * destination.Alpha * inverse / 255 + output / 2) / output),
        (UINT8)((source.Green * alpha + destination.Green * destination.Alpha * inverse / 255 + output / 2) / output),
        (UINT8)((source.Blue * alpha + destination.Blue * destination.Alpha * inverse / 255 + output / 2) / output),
        (UINT8)output};
}

static void message(UINT64 type, UINT64, UINT64 value)
{
    if (type == MSG_RESIZE) __atomic_store_n(&repaint, 1U, __ATOMIC_RELEASE);
    if (type == MSG_CHAR && (value & 255) == 'c') __atomic_store_n(&capture, 1U, __ATOMIC_RELEASE);
}

static bool paint()
{
    UINT64 width = 0, height = 0;
    xapi_GetWindowSize(window, &width, &height);
    if (width < 128 || height < 120) return false;
    INT64 result = xapi_BeginPaint(window, width, height);
    if (result < 0) return false;
    HDLE surface = (HDLE)result;
    xapi_DrawRect(surface, 0, 0, width - 1, height - 1, 0x1e3c5affU, true);
    xapi_DrawRect(surface, 39, 27, 8, 6, 0xc8501effU, true);
    XCOLORA pixels[16 * 8];
    XCOLOR  rgb[8 * 8];
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 16; ++x)
            pixels[y * 16 + x] = source_pixel(x, y);
    for (unsigned index = 0; index < 64; ++index)
        rgb[index] = {19, (UINT8)(index * 3), 201};
    xapi_WriteBufferA(surface, 48, 8, 16, 8, pixels);
    xapi_WriteBuffer(surface, 80, 8, 8, 8, rgb);
    xapi_DrawPNG(surface, 8, 32, 16, 8, (char *)"/system/resources/g2d-alpha.png");
    xapi_DrawLine(surface, 160, 8, 240, 48, 0x80d040ffU);
    xapi_DrawTextTop(surface, 8, 70, (char *)"CPU 2D: rectangle / copy / alpha", 12, 0xf0e0b0b0U);
    xapi_DrawTextTop(surface, 8, 105, (char *)"混色与文字渲染验证", 14, 0xffffffffU);
    xapi_RefreshWindow(surface);
    if (xapi_EndPaint(window, surface) != 0) return false;

    for (auto &pixel : expected)
        pixel = {30, 60, 90, 255};
    for (unsigned y = 6; y <= 27; ++y)
        for (unsigned x = 8; x <= 39; ++x)
            expected[y * 128 + x] = {200, 80, 30, 255};
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 16; ++x)
        {
            expected[(y + 8) * 128 + x + 48] = pixels[y * 16 + x];
            auto &destination                = expected[(y + 32) * 128 + x + 8];
            destination                      = old_blend(pixels[y * 16 + x], destination);
        }
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 8; ++x)
            expected[(y + 8) * 128 + x + 80] = {19, (UINT8)((y * 8 + x) * 3), 201, 255};
    memset(actual, 0xcd, sizeof(actual));
    xapi_ReadBufferA(window, 0, 0, 128, 48, (XCOLOR *)actual);
    unsigned mismatches = 0, filtered_differences = 0;
    for (unsigned index = 0; index < 128 * 48; ++index)
    {
        if (!memcmp(&actual[index], &expected[index], sizeof(XCOLORA))) continue;
        unsigned x = index % 128, y = index / 128;
        // PrintPicture always runs stb's resize filter, even at equal dimensions.
        // Its entire image region is checked by host framebuffer comparison against
        // the old renderer, not against unfiltered input PNG bytes.
        if (x >= 8 && x < 24 && y >= 32 && y < 40)
            ++filtered_differences;
        else
            ++mismatches;
    }
    char report[192];
    snprintf(report, sizeof(report),
             "G2D_QEMU_FRAME "
             "{\"sequence\":%u,\"width\":%llu,\"height\":%llu,\"mismatches\":%u,\"checked_pixels\":6016,\"filtered_"
             "input_differences\":%u}\n",
             ++frames, (unsigned long long)width, (unsigned long long)height, mismatches, filtered_differences);
    xapi_OutputSerial(report);
    return true;
}

static void screenshot()
{
    UINT32   width = 0, height = 0;
    INT64    status = (INT64)xapi_CaptureScreen(NULL, 0, &width, &height);
    XCOLORA *pixels = status == 0 ? (XCOLORA *)malloc((size_t)width * height * sizeof(XCOLORA)) : NULL;
    if (status == 0 && !pixels) status = -12;
    if (pixels)
    {
        for (unsigned attempt = 0; attempt < 30; ++attempt)
        {
            status = (INT64)xapi_CaptureScreen(pixels, (UINT64)width * height, &width, &height);
            if (status != -11) break;
            xapi_Sleep(30);
        }
        free(pixels);
    }
    char report[128];
    snprintf(report, sizeof(report), "G2D_QEMU_CAPTURE {\"status\":%lld,\"width\":%u,\"height\":%u}\n",
             (long long)status, width, height);
    xapi_OutputSerial(report);
}

extern "C" int main(int, char **, char **)
{
    XWINDOW description = {420, 260, (char *)"G2D Render Regression", XWIN_NORMAL | XWIN_SUPPORT_RESIZEABLE};
    xapi_CreateWindow(&window, &description);
    if (!window) return 1;
    SetMsgPrcor(window, message);
    while (true)
    {
        if (__atomic_exchange_n(&repaint, 0U, __ATOMIC_ACQ_REL) && !paint())
            __atomic_store_n(&repaint, 1U, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&capture, 0U, __ATOMIC_ACQ_REL)) screenshot();
        xapi_Sleep(30);
    }
}
