#pragma once

// Keep the geometry and sampler independent of XAPI so their edge cases can be
// exercised on the host as well as in the freestanding viewer.
struct PicturerPixel
{
    unsigned char r, g, b, a;
};

struct PicturerView
{
    int image_width, image_height;
    int width, height;
    double scale, x, y;
    bool fit;
};

static inline double picturer_clamp(double value, double low, double high)
{
    return value < low ? low : (value > high ? high : value);
}

static inline double picturer_fit_scale(const PicturerView &view)
{
    if (view.image_width <= 0 || view.image_height <= 0) return 1.0;
    double width = view.width > 32 ? view.width - 32 : 1;
    double height = view.height > 32 ? view.height - 32 : 1;
    double scale = width / view.image_width;
    if (height / view.image_height < scale) scale = height / view.image_height;
    return scale < 1.0 ? scale : 1.0;
}

static inline void picturer_clamp_position(PicturerView &view)
{
    double width = view.image_width * view.scale;
    double height = view.image_height * view.scale;
    view.x = width <= view.width ? (view.width - width) / 2 : picturer_clamp(view.x, view.width - width, 0);
    view.y = height <= view.height ? (view.height - height) / 2 : picturer_clamp(view.y, view.height - height, 0);
    // At 100%, align source pixels to display pixels even if centering an odd
    // image in an even viewport would otherwise introduce a half-pixel blur.
    if (view.scale == 1.0)
    {
        view.x = (int)view.x;
        view.y = (int)view.y;
    }
}

static inline void picturer_fit(PicturerView &view)
{
    view.fit = true;
    view.scale = picturer_fit_scale(view);
    view.x = (view.width - view.image_width * view.scale) / 2;
    view.y = (view.height - view.image_height * view.scale) / 2;
    picturer_clamp_position(view);
}

static inline void picturer_resize(PicturerView &view, int width, int height)
{
    // In manual mode preserve the source pixel at the center of the viewport.
    view.x += (width - view.width) / 2.0;
    view.y += (height - view.height) / 2.0;
    view.width = width > 0 ? width : 1;
    view.height = height > 0 ? height : 1;
    if (view.fit) picturer_fit(view);
    else picturer_clamp_position(view);
}

static inline void picturer_zoom(PicturerView &view, double scale, double anchor_x, double anchor_y)
{
    if (view.image_width <= 0 || view.image_height <= 0 || view.scale <= 0) return;
    // Very large images can fit below 10%; the first wheel step must not jump
    // straight to 10%. Manual zoom otherwise spans 10% through 800%.
    double minimum = picturer_fit_scale(view);
    if (minimum > 0.1) minimum = 0.1;
    scale = picturer_clamp(scale, minimum, 8.0);
    double ratio = scale / view.scale;
    view.x = anchor_x - (anchor_x - view.x) * ratio;
    view.y = anchor_y - (anchor_y - view.y) * ratio;
    view.scale = scale;
    view.fit = false;
    picturer_clamp_position(view);
}

static inline unsigned char picturer_lower(unsigned char ch)
{
    return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
}

static inline bool picturer_equal_ignore_case(const char *left, const char *right)
{
    while (*left && *right)
    {
        if (picturer_lower((unsigned char)*left++) != picturer_lower((unsigned char)*right++)) return false;
    }
    return *left == *right;
}

static inline bool picturer_image_path(const char *path)
{
    if (path == 0) return false;
    const char *extension = 0;
    for (const char *p = path; *p; ++p)
    {
        if (*p == '/') extension = 0;
        else if (*p == '.') extension = p + 1;
    }
    return extension && (picturer_equal_ignore_case(extension, "png") ||
                         picturer_equal_ignore_case(extension, "jpg") ||
                         picturer_equal_ignore_case(extension, "jpeg") ||
                         picturer_equal_ignore_case(extension, "bmp"));
}

static inline int picturer_natural_compare(const char *left, const char *right)
{
    const char *original_left = left;
    const char *original_right = right;
    while (*left && *right)
    {
        if (*left >= '0' && *left <= '9' && *right >= '0' && *right <= '9')
        {
            const char *a = left;
            const char *b = right;
            while (*a == '0') ++a;
            while (*b == '0') ++b;
            const char *a_end = a;
            const char *b_end = b;
            while (*a_end >= '0' && *a_end <= '9') ++a_end;
            while (*b_end >= '0' && *b_end <= '9') ++b_end;
            if (a_end - a != b_end - b) return a_end - a < b_end - b ? -1 : 1;
            while (a < a_end)
            {
                if (*a != *b) return *a < *b ? -1 : 1;
                ++a;
                ++b;
            }
            left = a_end;
            right = b_end;
            continue;
        }
        unsigned char a = picturer_lower((unsigned char)*left);
        unsigned char b = picturer_lower((unsigned char)*right);
        if (a != b) return a < b ? -1 : 1;
        ++left;
        ++right;
    }
    if (*left != *right) return *left ? 1 : -1;
    // Tie-break case and leading zeros to give qsort a deterministic total order.
    while (*original_left && *original_left == *original_right)
    {
        ++original_left;
        ++original_right;
    }
    unsigned char a = (unsigned char)*original_left;
    unsigned char b = (unsigned char)*original_right;
    return a == b ? 0 : (a < b ? -1 : 1);
}

static inline bool picturer_copy_path(char *out, int capacity, const char *path)
{
    if (out == 0 || capacity <= 0) return false;
    out[0] = '\0';
    if (path == 0) return false;
    int length = 0;
    while (path[length] && length < capacity - 1) ++length;
    if (path[length]) return false;
    for (int i = 0; i <= length; ++i) out[i] = path[i];
    return true;
}

static inline bool picturer_join_path(char *out, int capacity, const char *directory, const char *name)
{
    if (!picturer_copy_path(out, capacity, directory)) return false;
    int length = 0;
    while (out[length]) ++length;
    bool slash = length > 0 && out[length - 1] != '/';
    if (length + (slash ? 1 : 0) >= capacity) return false;
    if (slash) out[length++] = '/';
    if (!picturer_copy_path(out + length, capacity - length, name))
    {
        out[0] = '\0';
        return false;
    }
    return true;
}

// Bilinear filtering in premultiplied-alpha space prevents dark/colored fringes
// around transparent pixels. Composite against the checkerboard before uploading
// opaque RGBA: WriteBufferA copies pixels rather than blending them.
static inline PicturerPixel picturer_sample(const PicturerPixel *pixels, int width, int height,
                                          double source_x, double source_y, unsigned background)
{
    source_x = picturer_clamp(source_x, 0, width - 1);
    source_y = picturer_clamp(source_y, 0, height - 1);
    int x = (int)source_x;
    int y = (int)source_y;
    int next_x = x + 1 < width ? x + 1 : x;
    int next_y = y + 1 < height ? y + 1 : y;
    unsigned fx = (unsigned)((source_x - x) * 256);
    unsigned fy = (unsigned)((source_y - y) * 256);
    unsigned weights[4] = {(256 - fx) * (256 - fy), fx * (256 - fy), (256 - fx) * fy, fx * fy};
    const PicturerPixel *samples[4] = {pixels + y * width + x, pixels + y * width + next_x,
                                     pixels + next_y * width + x, pixels + next_y * width + next_x};
    unsigned alpha = 0, red = 0, green = 0, blue = 0;
    for (int i = 0; i < 4; ++i)
    {
        unsigned weight = weights[i] * samples[i]->a;
        alpha += weight;
        red += weight * samples[i]->r;
        green += weight * samples[i]->g;
        blue += weight * samples[i]->b;
    }
    const unsigned denominator = 255 * 65536;
    unsigned backdrop = background * (denominator - alpha) + denominator / 2;
    PicturerPixel result = {(unsigned char)((red + backdrop) / denominator),
                           (unsigned char)((green + backdrop) / denominator),
                           (unsigned char)((blue + backdrop) / denominator), 255};
    return result;
}

static inline void picturer_render(const PicturerView &view, const PicturerPixel *image, PicturerPixel *output)
{
    if (output == 0 || view.width <= 0 || view.height <= 0) return;
    bool loaded = image && view.image_width > 0 && view.image_height > 0 && view.scale > 0;
    double inverse = loaded ? 1.0 / view.scale : 1.0;
    for (int y = 0; y < view.height; ++y)
    {
        double source_y = (y + 0.5 - view.y) * inverse;
        for (int x = 0; x < view.width; ++x)
        {
            PicturerPixel pixel = {28, 30, 35, 255};
            double source_x = (x + 0.5 - view.x) * inverse;
            if (loaded && source_x >= 0 && source_y >= 0 && source_x < view.image_width &&
                source_y < view.image_height)
            {
                unsigned checker = ((x / 12 + y / 12) & 1) ? 204 : 232;
                pixel = picturer_sample(image, view.image_width, view.image_height,
                                         source_x - 0.5, source_y - 0.5, checker);
            }
            output[y * view.width + x] = pixel;
        }
    }
}
