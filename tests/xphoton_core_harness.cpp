#include "../user/xphoton/canvas.h"
#include "../user/xphoton/history.h"
#include "../user/xphoton/image_io.h"
#include "../user/xphoton/tools.h"
#include <cassert>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "../graphics/image/stbi.h"
#pragma GCC diagnostic pop

using namespace xphoton;

static int         malloc_failure = -1;
static int         rename_failure = 0, rename_count = 0;
static bool        fail_rollback = false, fail_sync = false, short_writes = false, interrupt_write = false;
extern "C" void   *__real_malloc(size_t);
extern "C" int     __real_rename(const char *, const char *);
extern "C" ssize_t __real_write(int, const void *, size_t);
extern "C" int     __real_fsync(int);

extern "C" void *__wrap_malloc(size_t size)
{
    if (malloc_failure == 0)
    {
        errno = ENOMEM;
        return nullptr;
    }
    if (malloc_failure > 0) --malloc_failure;
    return __real_malloc(size);
}

extern "C" int __wrap_rename(const char *source, const char *target)
{
    ++rename_count;
    // Match XJ380's delete-before-rename behavior, including a failed move.
    if (access(target, F_OK) == 0) assert(unlink(target) == 0);
    if (rename_count == rename_failure || (fail_rollback && rename_count == 3))
    {
        errno = EIO;
        return -1;
    }
    return __real_rename(source, target);
}

extern "C" ssize_t __wrap_write(int fd, const void *bytes, size_t length)
{
    if (interrupt_write)
    {
        interrupt_write = false;
        errno           = EINTR;
        return -1;
    }
    return __real_write(fd, bytes, short_writes && length > 7 ? 7 : length);
}

extern "C" int __wrap_fsync(int fd)
{
    if (fail_sync)
    {
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

static std::vector<Pixel> pixels(const Canvas &canvas)
{
    return {canvas.pixels, canvas.pixels + (size_t)canvas.width * canvas.height};
}

static void raster_tests()
{
    assert(!Canvas::valid_size(0, 1) && !Canvas::valid_size(-1, 32));
    assert(!Canvas::valid_size(8193, 1) && !Canvas::valid_size(8192, 8192));
    assert(Canvas::valid_size(8192, 1024));
    Canvas canvas;
    assert(canvas.create(128, 96));
    Pixel red = rgba(234, 19, 44), blue = rgba(20, 40, 240);
    draw_stroke(canvas, {0, 0}, {127, 95}, red, 1);
    for (int x = 0; x < 128; ++x)
    {
        bool found = false;
        for (int y = 0; y < 96; ++y)
            if (canvas.get(x, y) == red) found = true;
        assert(found); // Fast motion still produces a continuous stroke.
    }
    draw_stroke(canvas, {-10, 30}, {140, 30}, blue, 8);
    for (int x = 0; x < 128; ++x)
        assert(canvas.get(x, 30) == blue);
    canvas.fill(canvas.bounds(), 0xffffffff);
    draw_shape(canvas, RECTANGLE, {30, 40}, {10, 10}, red, blue, 2, OUTLINE_FILL);
    assert(canvas.get(10, 10) == red && canvas.get(11, 20) == red && canvas.get(20, 20) == blue);
    assert(canvas.get(9, 10) == 0xffffffff);
    draw_shape(canvas, ELLIPSE, {50, 10}, {90, 70}, red, blue, 2, OUTLINE_FILL);
    assert(canvas.get(70, 40) == blue && canvas.get(50, 10) == 0xffffffff);
    assert(canvas.get(70, 10) == red);
    draw_shape(canvas, ELLIPSE, {100, 10}, {100, 10}, blue, red, 1, OUTLINE);
    assert(canvas.get(100, 10) == blue);
    assert(constrain_shape({0, 0}, {90, 5}, LINE).y == 0);
    Point square = constrain_shape({12, 15}, {4, 50}, RECTANGLE);
    assert(square.x == -23 && square.y == 50);

    // A large fill and a barrier/hole exercise the heap scanline traversal.
    assert(canvas.create(1024, 768, 0));
    canvas.fill({500, 0, 1, 768}, red);
    canvas.fill({20, 20, 8, 8}, red);
    Rect dirty;
    assert(flood_fill(canvas, {0, 0}, blue, &dirty));
    assert(dirty.x == 0 && dirty.w == 500 && dirty.h == 768);
    assert(canvas.get(499, 767) == blue && canvas.get(501, 767) == 0 && canvas.get(21, 21) == red);
    assert(flood_fill(canvas, {0, 0}, blue, &dirty) && dirty.empty());
    assert(flood_fill(canvas, {-1, -1}, red, &dirty) && dirty.empty());
    auto original  = pixels(canvas);
    malloc_failure = 0;
    assert(!canvas.create(20, 20));
    malloc_failure = -1;
    assert(pixels(canvas) == original && canvas.width == 1024);
}

static void history_tests()
{
    Canvas canvas;
    assert(canvas.create(160, 120));
    History history;
    assert(history.begin(canvas));
    assert(history.commit(canvas) && !history.dirty() && !history.can_undo());
    assert(history.begin(canvas));
    canvas.fill({10, 20, 3, 4}, rgba(10, 20, 30));
    assert(history.commit(canvas));
    assert(history.dirty() && history.bytes_used() < 1024);
    auto first = pixels(canvas);
    history.mark_saved();
    assert(!history.dirty());
    assert(history.begin(canvas));
    draw_stroke(canvas, {3, 3}, {150, 110}, rgba(10, 200, 30), 7);
    assert(history.commit(canvas) && history.dirty());
    auto second = pixels(canvas);
    assert(history.undo(canvas) && pixels(canvas) == first && !history.dirty());
    assert(history.undo(canvas) && canvas.get(10, 20) == 0xffffffff && history.dirty());
    assert(history.redo(canvas) && pixels(canvas) == first && !history.dirty());
    assert(history.redo(canvas) && pixels(canvas) == second && history.dirty());
    assert(history.undo(canvas));
    assert(history.begin(canvas));
    canvas.set(100, 100, 0);
    assert(history.commit(canvas) && !history.can_redo());
    assert(history.undo(canvas) && pixels(canvas) == first);

    // Failed commit must restore pixels and keep the prior undo/redo branch.
    assert(history.begin(canvas));
    canvas.set(1, 1, 0);
    malloc_failure = 0;
    assert(!history.commit(canvas));
    malloc_failure = -1;
    assert(pixels(canvas) == first && history.can_redo() && !history.dirty());
    malloc_failure = 0;
    assert(!history.begin(canvas));
    malloc_failure = -1;
    assert(!history.active());
    assert(history.begin(canvas));
    assert(resize_image(canvas, 47, 23, true, 0));
    assert(history.commit(canvas));
    auto resized = pixels(canvas);
    assert(history.undo(canvas) && canvas.width == 160 && pixels(canvas) == first);
    assert(history.redo(canvas) && canvas.width == 47 && pixels(canvas) == resized);
    assert(history.begin(canvas));
    assert(resize_image(canvas, 40, 80, false, 0));
    history.cancel(canvas);
    assert(canvas.width == 47 && canvas.height == 23 && pixels(canvas) == resized);

    history.reset();
    assert(canvas.create(2, 2));
    for (int i = 0; i < 150; ++i)
    {
        assert(history.begin(canvas));
        canvas.set(0, 0, rgba(i, 1, 2));
        assert(history.commit(canvas));
    }
    int undos = 0;
    while (history.undo(canvas))
        ++undos;
    assert(undos == 128);
}

static void selection_transform_tests()
{
    Canvas canvas, selected;
    assert(canvas.create(3, 2));
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 3; ++x)
            canvas.set(x, y, rgba(x + 3 * y, 0, 0));
    auto original = pixels(canvas);
    assert(copy_region(canvas, {1, 0, 2, 2}, selected));
    assert(selected.width == 2 && selected.get(0, 1) == rgba(4, 0, 0));
    paste_region(canvas, selected, -1, -1);
    assert(canvas.get(0, 0) == rgba(5, 0, 0));
    for (int i = 0; i < 4; ++i)
        assert(transform_image(canvas, ROTATE_RIGHT));
    assert(canvas.width == 3 && canvas.height == 2 && canvas.get(0, 0) == rgba(5, 0, 0));
    for (int i = 0; i < 2; ++i)
        assert(transform_image(canvas, FLIP_HORIZONTAL));
    for (int i = 0; i < 2; ++i)
        assert(transform_image(canvas, FLIP_VERTICAL));
    assert(canvas.get(0, 0) == rgba(5, 0, 0));
    assert(resize_image(canvas, 6, 4, true, 0));
    assert(canvas.get(0, 0) == canvas.get(1, 1) && canvas.get(4, 2) == rgba(5, 0, 0));
    assert(resize_image(canvas, 8, 8, false, rgba(44, 55, 66)));
    assert(canvas.get(7, 7) == rgba(44, 55, 66));
    auto before = pixels(canvas);
    assert(!resize_image(canvas, 8192, 8192, true, 0));
    assert(pixels(canvas) == before);
    (void)original;
}

static void viewport_tests()
{
    Canvas canvas;
    assert(canvas.create(1000, 800));
    Viewport view = {
        {12, 150, 600, 400},
        100, 100, 120
    };
    Point before = view.image_point(canvas, 250, 300);
    view.zoom_at(canvas, 200, 250, 300);
    Point after = view.image_point(canvas, 250, 300);
    assert(abs(before.x - after.x) <= 1 && abs(before.y - after.y) <= 1);
    view.scroll_x = view.scroll_y = 999999;
    view.constrain(canvas);
    assert(view.scroll_x == 1400 && view.scroll_y == 1200);
    view.fit(canvas);
    assert(view.zoom >= 25 && view.zoom <= 100);
    Point origin = view.origin(canvas);
    assert(view.image_point(canvas, origin.x - 1, origin.y - 1).x < 0);
    auto original = pixels(canvas);
    view.area     = {0, 0, 16384, 16384};
    view.zoom_at(canvas, 25, 16000, 16000);
    view.zoom_at(canvas, 800, 16000, 16000);
    assert(pixels(canvas) == original);
}

static std::string read_file(const std::string &path)
{
    FILE *file = fopen(path.c_str(), "rb");
    assert(file);
    std::string data;
    char        buffer[4096];
    size_t      count;
    while ((count = fread(buffer, 1, sizeof(buffer), file)))
        data.append(buffer, count);
    assert(!ferror(file));
    fclose(file);
    return data;
}

static void io_tests(const std::string &directory)
{
    Canvas canvas;
    assert(canvas.create(7, 5));
    for (int y = 0; y < canvas.height; ++y)
        for (int x = 0; x < canvas.width; ++x)
            canvas.set(x, y, rgba(x * 30, y * 40, 99, (x + y) * 20));
    for (bool bmp : {false, true})
    {
        unsigned char *encoded = nullptr;
        size_t         length;
        assert(encode_image(canvas, bmp, &encoded, &length) == IO_OK);
        int            w = 0, h = 0, channels;
        unsigned char *decoded = stbi_load_from_memory(encoded, (int)length, &w, &h, &channels, 4);
        assert(decoded && w == canvas.width && h == canvas.height);
        assert(memcmp(decoded, canvas.pixels, (size_t)w * h * 4) == 0);
        stbi_image_free(decoded);
        free(encoded);
    }
    assert(writable_format("/tmp/PHOTO.PNG") && writable_format("foo.BmP") && !writable_format("foo.jpg"));
    std::string filename = directory + "/roundtrip.png";
    char        recovery[1024];
    short_writes = interrupt_write = true;
    assert(save_image(canvas, filename.c_str(), recovery, sizeof(recovery)) == IO_OK);
    short_writes         = false;
    std::string original = read_file(filename);
    canvas.fill(canvas.bounds(), rgba(9, 8, 7));
    fail_sync = true;
    assert(save_image(canvas, filename.c_str(), recovery, sizeof(recovery)) == IO_WRITE);
    fail_sync = false;
    assert(read_file(filename) == original);
    rename_count   = 0;
    rename_failure = 2;
    assert(save_image(canvas, filename.c_str(), recovery, sizeof(recovery)) == IO_WRITE);
    assert(read_file(filename) == original);
    rename_count   = 0;
    rename_failure = 1;
    assert(save_image(canvas, filename.c_str(), recovery, sizeof(recovery)) == IO_WRITE);
    assert(read_file(filename) == original);
    rename_count = rename_failure = 0;
    assert(save_image(canvas, filename.c_str(), recovery, sizeof(recovery)) == IO_OK);
    assert(read_file(filename) != original);
    std::string saved = read_file(filename);
    rename_count      = 0;
    rename_failure    = 2;
    fail_rollback     = true;
    assert(save_image(canvas, filename.c_str(), recovery, sizeof(recovery)) == IO_RECOVERY);
    assert(recovery[0] && read_file(recovery) == saved);
    rename_failure = 0;
    fail_rollback  = false;
    assert(save_image(canvas, (directory + "/no-parent/image.png").c_str(), recovery, sizeof(recovery)) == IO_WRITE);
    assert(save_image(canvas, (directory + "/picture.jpg").c_str(), recovery, sizeof(recovery)) == IO_FORMAT);
    assert(save_image(canvas, "", recovery, sizeof(recovery)) == IO_PATH);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    raster_tests();
    history_tests();
    selection_transform_tests();
    viewport_tests();
    io_tests(argv[1]);
    puts("xPhoton raster/history/viewport/codec/save recovery checks passed");
}
