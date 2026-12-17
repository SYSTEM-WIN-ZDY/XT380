#include "./include/xguiapi.h"
#include "./include/xshortcut.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

struct ShortcutIconCache
{
    char        source[XJ380_SHORTCUT_PATH_MAX];
    char        icon[XJ380_SHORTCUT_PATH_MAX];
    struct stat source_stamp;
    struct stat icon_stamp;
    uint32_t    size;
    XCOLORA    *pixels;
};

// Each shell surface has at most 256 entries. Cache uncomposited pixels so
// selection and dragging can blend the same image over different backgrounds.
static ShortcutIconCache shortcut_icons[256];
static unsigned          shortcut_icon_next;
static XCOLORA           shortcut_icon_background[128 * 128];

static bool shortcut_same_stamp(const struct stat &a, const struct stat &b)
{
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_mode == b.st_mode && a.st_size == b.st_size &&
           a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
           a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

extern "C" void xj380_clear_shortcut_icons(void)
{
    for (unsigned i = 0; i < 256; ++i)
    {
        free(shortcut_icons[i].pixels);
        memset(&shortcut_icons[i], 0, sizeof(shortcut_icons[i]));
    }
    shortcut_icon_next = 0;
}

extern "C" int xj380_shortcut_icons_changed(void)
{
    for (unsigned i = 0; i < 256; ++i)
    {
        const ShortcutIconCache &entry = shortcut_icons[i];
        if (!entry.size) continue;
        struct stat source = {}, icon = {};
        if (stat(entry.source, &source) < 0) memset(&source, 0, sizeof(source));
        if (entry.icon[0] && stat(entry.icon, &icon) < 0) memset(&icon, 0, sizeof(icon));
        if (!shortcut_same_stamp(entry.source_stamp, source) || !shortcut_same_stamp(entry.icon_stamp, icon)) return 1;
    }
    return 0;
}

struct ShortcutArrowPoint
{
    float x, y;
};

static constexpr ShortcutArrowPoint shortcut_arrow_tip         = {26.5f, 5.0f};
static constexpr ShortcutArrowPoint shortcut_arrow_shaft_start = {7.5f, 15.8f};
static constexpr ShortcutArrowPoint shortcut_arrow_axis        = {
    (shortcut_arrow_tip.x - shortcut_arrow_shaft_start.x) / 3,
    (shortcut_arrow_tip.y - shortcut_arrow_shaft_start.y) / 3,
};
static constexpr ShortcutArrowPoint shortcut_arrow_control = {shortcut_arrow_tip.x - shortcut_arrow_axis.x,
                                                              shortcut_arrow_tip.y - shortcut_arrow_axis.y};
// Derive the straight shaft and the head's bisector from one axis. The tail's
// final control point uses that axis too, making the curved join smooth.
static constexpr ShortcutArrowPoint shortcut_arrow_head[] = {
    {shortcut_arrow_control.x + shortcut_arrow_axis.y, shortcut_arrow_control.y - shortcut_arrow_axis.x},
    shortcut_arrow_tip,
    {shortcut_arrow_control.x - shortcut_arrow_axis.y, shortcut_arrow_control.y + shortcut_arrow_axis.x},
};

static float shortcut_arrow_segment(ShortcutArrowPoint point, ShortcutArrowPoint from, ShortcutArrowPoint to)
{
    float dx = to.x - from.x, dy = to.y - from.y;
    float t = ((point.x - from.x) * dx + (point.y - from.y) * dy) / (dx * dx + dy * dy);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    dx = point.x - from.x - t * dx;
    dy = point.y - from.y - t * dy;
    return dx * dx + dy * dy;
}

static bool shortcut_arrow_contains(ShortcutArrowPoint point, const ShortcutArrowPoint *points, unsigned count,
                                    float radius, float padding)
{
    float stroke = (radius + padding) * (radius + padding);
    for (unsigned i = 1; i < 3; ++i)
        if (shortcut_arrow_segment(point, shortcut_arrow_head[i - 1], shortcut_arrow_head[i]) <= stroke) return true;
    for (unsigned i = 1; i < count; ++i)
        if (shortcut_arrow_segment(point, points[i - 1], points[i]) <= stroke) return true;
    return false;
}

static void shortcut_make_badge(XCOLORA *pixels, uint32_t size, uint32_t design_size = 0)
{
    if (!design_size) design_size = size;
    // A flowing, round-capped tail joins an open, right-angled arrowhead. The
    // white contour and soft shadow follow only this silhouette; the rest of
    // the badge stays transparent so it belongs to the underlying file icon.
    static const ShortcutArrowPoint curves[][4] = {
        {{19, 23},                   {16, 24.6f},                                                                      {10, 24.8f}, {8, 23.3f}        },
        {{8, 23.3f},
         {4.9f, 21.4f},
         {shortcut_arrow_shaft_start.x - shortcut_arrow_axis.x * 0.4f,
          shortcut_arrow_shaft_start.y - shortcut_arrow_axis.y * 0.4f},
         shortcut_arrow_shaft_start                                                                                                                   },
        {shortcut_arrow_shaft_start,
         {shortcut_arrow_shaft_start.x + shortcut_arrow_axis.x, shortcut_arrow_shaft_start.y + shortcut_arrow_axis.y},
         shortcut_arrow_control,                                                                                                    shortcut_arrow_tip},
    };
    ShortcutArrowPoint points[37];
    points[0]     = curves[0][0];
    unsigned used = 1;
    for (unsigned curve = 0; curve < 3; ++curve)
        for (unsigned step = 1; step <= 12; ++step)
        {
            float                     t = step / 12.0f, u = 1 - t;
            const ShortcutArrowPoint *p = curves[curve];
            points[used++] = {u * u * u * p[0].x + 3 * u * u * t * p[1].x + 3 * u * t * t * p[2].x + t * t * t * p[3].x,
                              u * u * u * p[0].y + 3 * u * u * t * p[1].y + 3 * u * t * t * p[2].y +
                                  t * t * t * p[3].y};
        }
    // Keep the contour, stroke and shadow proportional when reducing a badge.
    float pixel = 32.0f / design_size, contour = 0.2f + pixel * 0.8f, radius = 1.55f;
    if (radius < 20.0f / design_size) radius = 20.0f / design_size;
    // Leave room for the rotated upper arm's white contour at list sizes.
    float y_offset = radius + contour - shortcut_arrow_head[0].y;
    if (y_offset < 0) y_offset = 0;
    for (uint32_t row = 0; row < size; ++row)
        for (uint32_t column = 0; column < size; ++column)
        {
            unsigned red = 0, green = 0, blue = 0, alpha = 0;
            // Supersample once per badge size; drawing cached badges performs
            // only alpha compositing, including in list rows and drag previews.
            for (unsigned sy = 0; sy < 4; ++sy)
                for (unsigned sx = 0; sx < 4; ++sx)
                {
                    ShortcutArrowPoint point = {(column + (sx + 0.5f) / 4) * 32 / size,
                                                (row + (sy + 0.5f) / 4) * 32 / size - y_offset};
                    XCOLORA            color = {};
                    if (shortcut_arrow_contains(point, points, used, radius, 0.2f))
                    {
                        float t = (point.y - 4) / 24;
                        if (t < 0) t = 0;
                        if (t > 1) t = 1;
                        color = {(uint8_t)(58 - 41 * t), (uint8_t)(145 - 59 * t), (uint8_t)(255 - 42 * t), 255};
                    }
                    else if (shortcut_arrow_contains(point, points, used, radius, contour))
                        color = {255, 255, 255, 255};
                    else
                    {
                        ShortcutArrowPoint shadow = {point.x - pixel * 0.25f, point.y - pixel * 0.65f};
                        if (shortcut_arrow_contains(shadow, points, used, radius, contour + pixel * 0.3f))
                            color = {10, 33, 69, 65};
                        else if (shortcut_arrow_contains(shadow, points, used, radius, contour + pixel * 0.9f))
                            color = {10, 33, 69, 22};
                    }
                    red   += color.Red * color.Alpha;
                    green += color.Green * color.Alpha;
                    blue  += color.Blue * color.Alpha;
                    alpha += color.Alpha;
                }
            pixels[row * size + column] = alpha ? XCOLORA{(uint8_t)(red / alpha), (uint8_t)(green / alpha),
                                                          (uint8_t)(blue / alpha), (uint8_t)((alpha + 8) / 16)}
                                                : XCOLORA{};
        }
}

static void shortcut_overlay_arrow(XCOLORA *pixels, uint32_t size)
{
    static XCOLORA  cached[32 * 32];
    static uint32_t cached_design_size;
    uint32_t        design_size = size / 3;
    if (design_size < 10) design_size = 10;
    if (design_size > 32) design_size = 32;
    if (design_size > size) design_size = size;
    uint32_t badge = (design_size * 3 + 2) / 5;
    if (!badge) badge = 1;
    if (design_size != cached_design_size)
    {
        shortcut_make_badge(cached, badge, design_size);
        cached_design_size = design_size;
    }
    uint32_t top = size - badge;
    for (uint32_t row = 0; row < badge; ++row)
        for (uint32_t column = 0; column < badge; ++column)
        {
            const XCOLORA &foreground = cached[row * badge + column];
            XCOLORA       &background = pixels[(top + row) * size + column];
            unsigned       alpha      = foreground.Alpha;
            background.Red            = (foreground.Red * alpha + background.Red * (255 - alpha) + 127) / 255;
            background.Green          = (foreground.Green * alpha + background.Green * (255 - alpha) + 127) / 255;
            background.Blue           = (foreground.Blue * alpha + background.Blue * (255 - alpha) + 127) / 255;
            background.Alpha          = 255;
        }
}

static int draw_shortcut_icon(uint64_t handle, int32_t x, int32_t y, uint32_t size, const char *path, bool cached_only)
{
    if (!xj380_is_shortcut(path)) return 0;
    if (!size || size > 128 || x < 0 || y < 0 || strlen(path) >= XJ380_SHORTCUT_PATH_MAX) return 0;
    ShortcutIconCache *entry = NULL;
    for (unsigned i = 0; i < 256; ++i)
        if (shortcut_icons[i].size == size && !strcmp(shortcut_icons[i].source, path))
        {
            entry = &shortcut_icons[i];
            break;
        }
    if (!cached_only)
    {
        struct stat source_stamp = {}, icon_stamp = {};
        if (stat(path, &source_stamp) < 0) memset(&source_stamp, 0, sizeof(source_stamp));
        if (entry && entry->icon[0] && stat(entry->icon, &icon_stamp) < 0) memset(&icon_stamp, 0, sizeof(icon_stamp));
        if (!entry || !shortcut_same_stamp(entry->source_stamp, source_stamp) ||
            !shortcut_same_stamp(entry->icon_stamp, icon_stamp))
        {
            if (!entry) entry = &shortcut_icons[shortcut_icon_next++ % 256];
            free(entry->pixels);
            memset(entry, 0, sizeof(*entry));
            strcpy(entry->source, path);
            entry->source_stamp = source_stamp;
            entry->size         = size;
            XShortcutInfo link;
            if (xj380_read_shortcut(path, &link) == 0 && link.icon[0])
            {
                strcpy(entry->icon, link.icon);
                if (stat(entry->icon, &entry->icon_stamp) < 0) memset(&entry->icon_stamp, 0, sizeof(entry->icon_stamp));
                if (S_ISREG(entry->icon_stamp.st_mode))
                {
                    entry->pixels = (XCOLORA *)malloc((size_t)size * size * sizeof(XCOLORA));
                    if (entry->pixels && !xapi_LoadPicture(entry->pixels, size, size, entry->icon))
                    {
                        free(entry->pixels);
                        entry->pixels = NULL;
                    }
                }
            }
        }
    }
    const XCOLORA *pixels = entry ? entry->pixels : NULL;
    if (!pixels)
    {
        uint32_t width = size * 3 / 4;
        if (!width) width = 1;
        xapi_DrawFA(handle, x + (size - width) / 2, y, width, (char *)"file", false);
    }

    // WriteBufferA copies RGBA verbatim. Blend here to preserve wallpaper and
    // highlighted rows instead of replacing them with transparent pixels.
    xapi_ReadBufferA(handle, x, y, size, size, (XCOLOR *)shortcut_icon_background);
    for (size_t i = 0; pixels && i < (size_t)size * size; ++i)
    {
        const XCOLORA &foreground = pixels[i];
        XCOLORA       &background = shortcut_icon_background[i];
        unsigned       alpha      = foreground.Alpha;
        background.Red            = (foreground.Red * alpha + background.Red * (255 - alpha) + 127) / 255;
        background.Green          = (foreground.Green * alpha + background.Green * (255 - alpha) + 127) / 255;
        background.Blue           = (foreground.Blue * alpha + background.Blue * (255 - alpha) + 127) / 255;
        background.Alpha          = 255;
    }
    shortcut_overlay_arrow(shortcut_icon_background, size);
    xapi_WriteBufferA(handle, x, y, size, size, shortcut_icon_background);
    return 1;
}

extern "C" int xj380_draw_shortcut_icon(uint64_t handle, int32_t x, int32_t y, uint32_t size, const char *path)
{
    return draw_shortcut_icon(handle, x, y, size, path, false);
}

extern "C" int xj380_draw_cached_shortcut_icon(uint64_t handle, int32_t x, int32_t y, uint32_t size, const char *path)
{
    return draw_shortcut_icon(handle, x, y, size, path, true);
}
