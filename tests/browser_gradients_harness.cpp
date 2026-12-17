#include "browser_gradients.h"
#include <cassert>
#include <cstdio>
#include <limits>

using Layer = litehtml::background_layer;

static Layer layer(float width = 8, float height = 4)
{
    Layer result;
    result.origin_box = result.border_box = result.clip_box = {0, 0, width, height};
    result.repeat = litehtml::background_repeat_no_repeat;
    return result;
}

static bool near(unsigned value, unsigned expected, unsigned tolerance = 1)
{
    return value + tolerance >= expected && expected + tolerance >= value;
}

static bool same(XCOLORA a, XCOLORA b)
{
    return a.Red == b.Red && a.Green == b.Green && a.Blue == b.Blue && a.Alpha == b.Alpha;
}

static void red_blue(Layer::gradient_base &gradient)
{
    gradient.color_points = {{0, {255, 0, 0}}, {1, {0, 0, 255}}};
}

static void stop_fixup()
{
    using namespace litehtml;
    const web_color red {255, 0, 0}, white {255, 255, 255}, black {0, 0, 0}, blue {0, 0, 255};
    Layer::gradient_base points;
    assert(points.prepare_color_points(100, _linear_gradient_,
        {{red, css_length(40, css_units_percentage)}, {white}, {black}, {blue}}));
    assert(points.color_points.size() == 4 && !points.repeating);
    assert(points.color_points[0].offset == .4f && points.color_points[1].offset == .6f &&
           points.color_points[2].offset == .8f && points.color_points[3].offset == 1);
    assert(points.prepare_color_points(100, _linear_gradient_,
        {{red, css_length(-50, css_units_percentage)}, {white}, {blue}}));
    assert(points.color_points[1].offset == .25f);
    assert(points.prepare_color_points(100, _linear_gradient_,
        {{red, css_length(20)}, {white, css_length(0)}, {blue, css_length(40)}}));
    assert(points.color_points[0].offset == .2f && points.color_points[1].offset == .2f &&
           points.color_points[2].offset == .4f);
    assert(points.prepare_color_points(100, _linear_gradient_, {{red, css_length(0)}, {blue, css_length(0)}}));
    assert(points.color_points.size() == 2 && points.color_points.back().offset == 0);
    assert(points.prepare_color_points(100, _linear_gradient_,
        {{red}, {white}, gradient::color_stop(css_length(20, css_units_percentage)), {blue}}));
    assert(points.color_points[1].offset == .1f && *points.color_points[1].hint == .2f);
    assert(points.prepare_color_points(100, _repeating_linear_gradient_,
        {{red, css_length(0)}, {white, css_length(.1f)}, {blue, css_length(.2f)}}));
    assert(points.repeating && points.color_points.size() == 3); // No period expansion.
    std::vector<gradient::color_stop> excessive(4097, gradient::color_stop(red));
    assert(!points.prepare_color_points(100, _linear_gradient_, excessive));
    assert(!points.prepare_color_points(100, _linear_gradient_,
        {{red, css_length(std::numeric_limits<float>::infinity())}, {blue}}));
    assert(!points.prepare_color_points(100, _linear_gradient_, {{red}, gradient::color_stop(css_length(50))}));
}

int main()
{
    stop_fixup();
    BrowserGradientRaster raster;
    auto box = layer();
    Layer::linear_gradient linear;
    linear.start = {0, 0}; linear.end = {8, 0}; red_blue(linear);
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(raster.image.width == 8 && raster.image.height == 4);
    assert(near(raster.image.pixels[0].Red, 239) && near(raster.image.pixels[0].Blue, 16));
    assert(near(raster.image.pixels[7].Red, 16) && near(raster.image.pixels[7].Blue, 239));
    const auto original = raster.image.pixels;
    linear.start = {8, 0}; linear.end = {0, 0};
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(same(raster.image.pixels[0], original[7]));
    linear.start = {0, 0}; linear.end = {0, 4};
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(near(raster.image.pixels[0].Blue, 32) && near(raster.image.pixels[24].Blue, 223));
    linear.end = {8, 4};
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(near(raster.image.pixels[0].Blue, 19) && near(raster.image.pixels[31].Blue, 236));

    auto negative = layer();
    negative.origin_box = negative.border_box = negative.clip_box = {-4, -2, 8, 4};
    linear.start = {-4, -2}; linear.end = {4, -2};
    assert(browser_raster_linear_gradient(negative, negative.clip_box, linear, raster));
    assert(raster.bounds.x == -4 && raster.bounds.y == -2);
    for (std::size_t i = 0; i < original.size(); ++i) assert(same(original[i], raster.image.pixels[i]));
    linear.start = {0, 0}; linear.end = {8, 0};
    box.clip_box = {2, 1, 4, 2};
    assert(browser_raster_linear_gradient(box, {3, 0, 3, 4}, linear, raster));
    assert(raster.bounds.x == 3 && raster.bounds.y == 1 && raster.image.width == 3 && raster.image.height == 2);
    assert(same(raster.image.pixels[0], original[3])); // Clipping does not restart the gradient.

    box = layer(6, 2); box.origin_box = {0, 0, 2, 1};
    linear.start = {0, 0}; linear.end = {2, 0};
    box.repeat = litehtml::background_repeat_repeat_x;
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(same(raster.image.pixels[0], raster.image.pixels[2]) && same(raster.image.pixels[1], raster.image.pixels[5]));
    assert(raster.image.pixels[6].Alpha == 0);
    box.repeat = litehtml::background_repeat_repeat;
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(same(raster.image.pixels[0], raster.image.pixels[6]));
    box.origin_box = {-1, -1, 2, 1};
    linear.start = {-1, -1}; linear.end = {1, -1};
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(near(raster.image.pixels[0].Blue, 191) && near(raster.image.pixels[1].Blue, 64));
    assert(same(raster.image.pixels[0], raster.image.pixels[2]) &&
           same(raster.image.pixels[0], raster.image.pixels[6]));
    box.origin_box = {0, 0, 2, 1};
    linear.start = {0, 0}; linear.end = {2, 0};
    box.repeat = litehtml::background_repeat_no_repeat;
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(raster.image.pixels[2].Alpha == 0);

    box = layer(9, 1); linear.start = {.5f, 0}; linear.end = {8.5f, 0};
    linear.color_points = {{0, {255, 0, 0}}, {.5f, {255, 0, 0}}, {.5f, {0, 0, 255}}, {1, {0, 0, 255}}};
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(raster.image.pixels[3].Red == 255 && raster.image.pixels[4].Blue == 255);
    red_blue(linear); linear.color_points[0].hint = .25f;
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(near(raster.image.pixels[2].Red, 128) && near(raster.image.pixels[2].Blue, 128));
    red_blue(linear); linear.color_points[0].color.alpha = 0;
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    const auto transparent = raster.image.pixels[4];
    assert(transparent.Red == 0 && transparent.Blue == 255 && near(transparent.Alpha, 128));
    red_blue(linear); linear.color_space = litehtml::color_space_srgb_linear;
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(near(raster.image.pixels[4].Red, 188) && near(raster.image.pixels[4].Blue, 188));
    linear.color_space = litehtml::color_space_oklab;
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    const auto oklab = raster.image.pixels[4];
    assert(near(oklab.Red, 140, 2) && near(oklab.Green, 83, 2) && near(oklab.Blue, 162, 2));
    linear.color_space = litehtml::color_space_hsl;
    assert(!browser_raster_linear_gradient(box, box.clip_box, linear, raster) && raster.image.empty());

    box = layer(9, 9);
    Layer::radial_gradient radial;
    radial.position = {4.5f, 4.5f}; radial.radius = {4, 4}; red_blue(radial);
    assert(browser_raster_radial_gradient(box, box.clip_box, radial, raster));
    assert(raster.image.pixels[4 * 9 + 4].Red == 255 && raster.image.pixels[4 * 9 + 8].Blue == 255);
    assert(raster.image.pixels[0].Blue == 255);
    radial.radius = {4, 2};
    assert(browser_raster_radial_gradient(box, box.clip_box, radial, raster));
    assert(near(raster.image.pixels[4 * 9 + 6].Red, 128) && raster.image.pixels[6 * 9 + 4].Blue == 255);
    radial.radius.x = 0;
    assert(browser_raster_radial_gradient(box, box.clip_box, radial, raster));
    assert(raster.image.pixels[4 * 9 + 4].Blue == 255);

    Layer::conic_gradient conic;
    conic.position = {4.5f, 4.5f};
    conic.color_points = {{0, {255, 0, 0}}, {.25f, {0, 255, 0}}, {.5f, {0, 0, 255}},
                         {.75f, {255, 255, 255}}, {1, {255, 0, 0}}};
    assert(browser_raster_conic_gradient(box, box.clip_box, conic, raster));
    assert(raster.image.pixels[4].Red == 255 && raster.image.pixels[4 * 9 + 8].Green == 255);
    assert(raster.image.pixels[8 * 9 + 4].Blue == 255 && raster.image.pixels[4 * 9].Red == 255);
    conic.angle = 90;
    assert(browser_raster_conic_gradient(box, box.clip_box, conic, raster));
    assert(raster.image.pixels[4 * 9 + 8].Red == 255 && raster.image.pixels[4].Blue == 255);

    box = layer(8, 8);
    box.border_radius.top_left_x = box.border_radius.top_left_y = 4;
    box.border_radius.top_right_x = box.border_radius.top_right_y = 4;
    box.border_radius.bottom_left_x = box.border_radius.bottom_left_y = 4;
    box.border_radius.bottom_right_x = box.border_radius.bottom_right_y = 4;
    linear.color_space = litehtml::color_space_srgb;
    linear.color_points = {{0, {255, 0, 0}}, {1, {255, 0, 0}}};
    linear.start = {0, 0}; linear.end = {8, 0};
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(raster.image.pixels[0].Alpha == 0 && raster.image.pixels[4 * 8 + 4].Alpha == 255);
    assert(raster.image.pixels[1].Alpha > 0 && raster.image.pixels[1].Alpha < 255);
    box = layer(5000, 5000);
    assert(!browser_raster_linear_gradient(box, box.clip_box, linear, raster) && raster.image.empty());
    box = layer(); linear.start.x = std::numeric_limits<float>::quiet_NaN();
    assert(!browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    linear.start.x = 0; linear.color_points[0].offset = std::numeric_limits<float>::infinity();
    assert(!browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    linear.color_points.assign(5000, {0, {255, 0, 0}});
    assert(!browser_raster_linear_gradient(box, box.clip_box, linear, raster));

    box = layer(17, 1); linear.start = {.5f, 0}; linear.end = {8.5f, 0};
    linear.repeating = true;
    linear.color_points = {{-1, {255, 0, 0}}, {0, {0, 0, 255}}};
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(same(raster.image.pixels[0], raster.image.pixels[8]) &&
           same(raster.image.pixels[4], raster.image.pixels[12]));
    assert(raster.image.pixels[0].Red == 255 && near(raster.image.pixels[4].Blue, 128));
    linear.color_points = {{.5f, {255, 0, 0}}, {.5f, {255, 255, 255}}, {.5f, {0, 0, 255}}};
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(near(raster.image.pixels[0].Red, 191) && near(raster.image.pixels[0].Green, 128) &&
           near(raster.image.pixels[0].Blue, 191));
    assert(same(raster.image.pixels[0], raster.image.pixels[16]));
    linear.color_points[1].offset += .001f; linear.color_points[2].offset += .002f;
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(near(raster.image.pixels[0].Red, 191) && near(raster.image.pixels[0].Green, 128) &&
           near(raster.image.pixels[0].Blue, 191));
    linear.color_points = {{0, {255, 0, 0, 0}}, {0, {0, 0, 255, 255}}};
    assert(browser_raster_linear_gradient(box, box.clip_box, linear, raster));
    assert(raster.image.pixels[0].Red == 0 && raster.image.pixels[0].Blue == 255 &&
           near(raster.image.pixels[0].Alpha, 128));
    radial.repeating = true; radial.radius = {0, 4}; red_blue(radial);
    box = layer(9, 9);
    assert(browser_raster_radial_gradient(box, box.clip_box, radial, raster));
    assert(near(raster.image.pixels[0].Red, 128) && near(raster.image.pixels[0].Blue, 128));
    std::puts("gradient pixels: direction, clipping, repeat, alpha, stops/hints, color spaces, radial/conic and budgets PASS");
}
