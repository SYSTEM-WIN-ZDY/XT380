#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <random>
#include <string>
#include <vector>
#include "../user/picturer/picturer_view.h"

static void near(double a, double b)
{
    assert(std::abs(a - b) < 1e-8);
}

static void geometry()
{
    PicturerView view = {1600, 900, 800, 600, 1, 0, 0, true};
    picturer_fit(view);
    near(view.scale, 0.48);
    near(view.x, 16);
    near(view.y, 84);
    double source_x = (400 - view.x) / view.scale;
    double source_y = (300 - view.y) / view.scale;
    picturer_zoom(view, 2, 400, 300);
    assert(!view.fit);
    near((400 - view.x) / view.scale, source_x);
    near((300 - view.y) / view.scale, source_y);
    picturer_resize(view, 600, 400);
    near((300 - view.x) / view.scale, source_x);
    near((200 - view.y) / view.scale, source_y);
    view.x = 1e8;
    view.y = -1e8;
    picturer_clamp_position(view);
    near(view.x, 0);
    near(view.y, 400 - 1800);
    picturer_zoom(view, 1000, 300, 200);
    near(view.scale, 8);
    picturer_fit(view);
    assert(view.fit);
    PicturerView small = {20, 10, 800, 600, 1, 0, 0, true};
    picturer_fit(small);
    near(small.scale, 1);
    near(small.x, 390);
    near(small.y, 295);
    PicturerView enormous = {32768, 100, 100, 80, 1, 0, 0, true};
    picturer_fit(enormous);
    double scale = enormous.scale;
    picturer_zoom(enormous, scale * 1.25, 50, 40);
    near(enormous.scale, scale * 1.25);
    picturer_resize(enormous, 0, 0);
    assert(enormous.width == 1 && enormous.height == 1 && std::isfinite(enormous.scale));
}

static void names_and_paths()
{
    assert(picturer_image_path("/Pictures/照片.PNG"));
    assert(picturer_image_path("photo.JpEg"));
    assert(picturer_image_path("photo.bmp"));
    assert(!picturer_image_path("/directory.png/file"));
    assert(!picturer_image_path("photo.png.bak"));
    assert(!picturer_image_path(nullptr));
    std::vector<std::string> names = {"10.jpg", "02.jpg", "2.jpg", "1.png", "9999999999999999999999999.jpg",
                                     "10000000000000000000000000.jpg", "000.jpg", "0.jpg", "A.png", "a.png"};
    std::sort(names.begin(), names.end(), [](const std::string &a, const std::string &b) {
        return picturer_natural_compare(a.c_str(), b.c_str()) < 0;
    });
    auto position = [&](const std::string &value) {
        return std::find(names.begin(), names.end(), value) - names.begin();
    };
    assert(position("1.png") < position("2.jpg"));
    assert(position("2.jpg") < position("10.jpg"));
    assert(position("9999999999999999999999999.jpg") < position("10000000000000000000000000.jpg"));
    for (const auto &a : names)
        for (const auto &b : names)
            assert((picturer_natural_compare(a.c_str(), b.c_str()) < 0) ==
                   (picturer_natural_compare(b.c_str(), a.c_str()) > 0));
    char path[12];
    assert(picturer_join_path(path, sizeof(path), "/", "2.jpg"));
    assert(!std::strcmp(path, "/2.jpg"));
    assert(picturer_join_path(path, sizeof(path), "/pics/", "2.jpg"));
    assert(!std::strcmp(path, "/pics/2.jpg"));
    assert(!picturer_join_path(path, sizeof(path), "/long/path", "2.jpg"));
    assert(!picturer_copy_path(path, sizeof(path), "/a/very/long/path"));
    assert(path[0] == '\0');
}

static void pixels()
{
    PicturerPixel image[4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255}};
    PicturerPixel output[6] = {};
    output[0].r = output[5].r = 123;
    PicturerView view = {2, 2, 2, 2, 1, 0, 0, false};
    picturer_render(view, image, output + 1);
    assert(!std::memcmp(image, output + 1, sizeof(image)));
    assert(output[0].r == 123 && output[5].r == 123);
    PicturerPixel transparent[2] = {{255, 0, 0, 255}, {0, 0, 255, 0}};
    PicturerPixel mixed = picturer_sample(transparent, 2, 1, 0.5, 0, 0);
    assert(mixed.r == 128 && mixed.g == 0 && mixed.b == 0 && mixed.a == 255);
    mixed = picturer_sample(transparent + 1, 1, 1, 0, 0, 232);
    assert(mixed.r == 232 && mixed.g == 232 && mixed.b == 232 && mixed.a == 255);
    mixed = picturer_sample(image + 3, 1, 1, 0, 0, 232);
    assert(mixed.r == 255 && mixed.g == 255 && mixed.b == 255 && mixed.a == 255);
    PicturerView odd = {2, 1, 37, 36, 1, 0, 0, true};
    picturer_fit(odd);
    assert(odd.scale == 1 && odd.x == 17 && odd.y == 17);
    std::vector<PicturerPixel> native(37 * 36);
    picturer_render(odd, image, native.data());
    assert(!std::memcmp(native.data() + 17 * 37 + 17, image, 2 * sizeof(PicturerPixel)));

    std::mt19937 random(380);
    for (int trial = 0; trial < 1000; ++trial)
    {
        int iw = random() % 8 + 1, ih = random() % 8 + 1;
        int width = random() % 11 + 1, height = random() % 11 + 1;
        std::vector<PicturerPixel> source(iw * ih);
        for (auto &pixel : source)
            pixel = {(unsigned char)random(), (unsigned char)random(),
                     (unsigned char)random(), (unsigned char)random()};
        PicturerView sample = {iw, ih, width, height, 1, 0, 0, true};
        picturer_fit(sample);
        picturer_zoom(sample, (random() % 800 + 1) / 100.0, width / 2, height / 2);
        sample.x -= random() % 10;
        sample.y -= random() % 10;
        picturer_clamp_position(sample);
        std::vector<PicturerPixel> destination(width * height + 2);
        destination.front().r = 31;
        destination.back().r = 47;
        picturer_render(sample, source.data(), destination.data() + 1);
        assert(destination.front().r == 31 && destination.back().r == 47);
        for (int i = 1; i <= width * height; ++i) assert(destination[i].a == 255);
    }
}

int main()
{
    geometry();
    names_and_paths();
    pixels();
}
