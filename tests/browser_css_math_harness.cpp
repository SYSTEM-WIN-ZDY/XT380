#include "browser_parser_memory.h"
#include <litehtml.h>
#include <litehtml/css_parser.h>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>

class MathContainer final : public litehtml::document_container
{
public:
    litehtml::uint_ptr create_font(const litehtml::font_description &description, const litehtml::document *,
                                   litehtml::font_metrics *metrics) override
    {
        if (metrics != nullptr)
        {
            *metrics = {};
            metrics->font_size = description.size;
            metrics->height = description.size;
            metrics->ascent = description.size;
            metrics->ch_width = description.size / 2;
            metrics->x_height = description.size / 2;
        }
        return 1;
    }
    void delete_font(litehtml::uint_ptr) override {}
    litehtml::pixel_t text_width(const char *text, litehtml::uint_ptr) override { return std::strlen(text) * 8; }
    void draw_text(litehtml::uint_ptr, const char *, litehtml::uint_ptr, litehtml::web_color,
                   const litehtml::position &) override {}
    litehtml::pixel_t pt_to_px(float points) const override { return points * 96 / 72; }
    litehtml::pixel_t get_default_font_size() const override { return 16; }
    const char *get_default_font_name() const override { return "sans"; }
    void draw_list_marker(litehtml::uint_ptr, const litehtml::list_marker &) override {}
    void load_image(const char *, const char *, bool) override {}
    void get_image_size(const char *, const char *, litehtml::size &size) override { size = {}; }
    void draw_image(litehtml::uint_ptr, const litehtml::background_layer &, const std::string &,
                    const std::string &) override {}
    void draw_solid_fill(litehtml::uint_ptr, const litehtml::background_layer &, const litehtml::web_color &) override {}
    void draw_linear_gradient(litehtml::uint_ptr, const litehtml::background_layer &,
                              const litehtml::background_layer::linear_gradient &) override {}
    void draw_radial_gradient(litehtml::uint_ptr, const litehtml::background_layer &,
                              const litehtml::background_layer::radial_gradient &) override {}
    void draw_conic_gradient(litehtml::uint_ptr, const litehtml::background_layer &,
                             const litehtml::background_layer::conic_gradient &) override {}
    void draw_borders(litehtml::uint_ptr, const litehtml::borders &, const litehtml::position &, bool) override {}
    void set_caption(const char *) override {}
    void set_base_url(const char *) override {}
    void link(const std::shared_ptr<litehtml::document> &, const litehtml::element::ptr &) override {}
    void on_anchor_click(const char *, const litehtml::element::ptr &) override {}
    void on_mouse_event(const litehtml::element::ptr &, litehtml::mouse_event) override {}
    void set_cursor(const char *) override {}
    void transform_text(litehtml::string &, litehtml::text_transform) override {}
    void import_css(litehtml::string &text, const litehtml::string &, litehtml::string &) override { text.clear(); }
    void set_clip(const litehtml::position &, const litehtml::border_radiuses &) override {}
    void del_clip() override {}
    void get_viewport(litehtml::position &position) const override { position = litehtml::position(0, 0, 1010, 664); }
    litehtml::element::ptr create_element(const char *, const litehtml::string_map &,
                                         const std::shared_ptr<litehtml::document> &) override { return nullptr; }
    void get_media_features(litehtml::media_features &features) const override
    {
        features = {};
        features.type = litehtml::media_type_screen;
        features.width = features.device_width = 1010;
        features.height = features.device_height = 664;
        features.color = 8;
        features.resolution = 96;
    }
    void get_language(litehtml::string &language, litehtml::string &culture) const override
    {
        language = "en";
        culture = "US";
    }
};


static litehtml::css_length length(const std::string &source, int options = litehtml::f_length_percentage)
{
    auto tokens = litehtml::normalize(source, litehtml::f_componentize | litehtml::f_remove_whitespace);
    litehtml::css_length value;
    if (tokens.size() != 1 || !value.from_token(tokens[0], options))
    {
        std::fprintf(stderr, "math unexpectedly rejected: %s\n", source.c_str());
        std::abort();
    }
    return value;
}

static void reject(const std::string &source, int options = litehtml::f_length_percentage)
{
    auto tokens = litehtml::normalize(source, litehtml::f_componentize | litehtml::f_remove_whitespace);
    litehtml::css_length value;
    assert(tokens.size() != 1 || !value.from_token(tokens[0], options));
}

static void near(float value, float expected, const char *context = "")
{
    if (std::fabs(value - expected) > 0.02f)
    {
        std::fprintf(stderr, "%s expected %.4f, got %.4f\n", context, expected, value);
        std::abort();
    }
}

int main()
{
    using namespace litehtml;
    near(length("calc(2 + 3 * 4)", f_number).val(), 14);
    near(length("calc((2 + 3) * 4)", f_number).val(), 20);
    near(length("calc(-1.5)", f_integer).val(), -1);
    near(length("calc(1.5)", f_integer).val(), 2);
    near(length("min(30%, 20%)").calc_percent(200), 40);
    near(length("calc(12 / 3)", f_number).val(), 4);
    reject("calc(1px + 2)");
    reject("calc(0)", f_length);
    reject("calc(1% + 1px)", f_length);
    reject("calc(1px * 2px)");
    reject("calc(1px / 2px)");
    reject("calc(1px / 0)");
    reject("calc(1px / (2 - 2))");
    reject("calc(1px +)");
    reject("calc(1px+ 2px)");
    reject("calc(1px +2px)");
    reject("calc(1px+2px)");
    reject("calc(10px- 2px)");
    reject("calc(1px 2px)");
    reject("min()");
    reject("max(1px,)");
    reject("clamp(1px, 2px)");
    reject("clamp(1px, 2px, 3px, 4px)");
    reject("calc(1bogus + 1px)");
    reject("calc(NaN * 1px)");
    reject("calc(infinity * 1px)");
    reject("calc(1e400px + 1px)");
    reject("calc(1e30px * 1e30)");
    std::string nested = "1px";
    for (unsigned i = 0; i < 40; ++i) nested = "calc(" + nested + ")";
    reject(nested);
    std::string wide = "calc(1px";
    for (unsigned i = 0; i < 260; ++i) wide += " + 1px";
    reject(wide + ")");

    MathContainer container;
    BrowserParserScope scope;
    const std::string html =
        "<style>body{margin:0}.parent{width:400px;font-size:20px}"
        ".parent{--gap:10px}#vars{width:calc(var( --gap ) + var(--gap))}"
        "#fallback{width:calc(20px + var(--missing, 5px))}"
        "#indent{width:200px;text-indent:calc(10% + 5px)}"
        "#mixed{width:calc(50% - 20px);height:10px}"
        "#nested{width:min(90%,calc(100% - 60px));height:10px}"
        "#pad{width:200px;padding:clamp(24px,6vw,112px)}"
        "#hero{min-height:calc(100svh - 64px)}"
        "#headline{font-size:clamp(40px,4.1vw,66px)}"
        "#font{font-size:calc(100% + 4px)}"
        "#positive{width:calc(10px - 20px);height:10px}"
        "#automatic{height:calc(100% - 20px)}#automatic>div{height:30px}"
        "#fixed{height:150px}#fixed>div{height:calc(100% - 20px)}"
        "#auto-column{display:flex;flex-direction:column}"
        "#auto-column>div{flex-basis:calc(0% + 0px)}#auto-column p{height:30px;margin:0}"
        "#fixed-column{display:flex;flex-direction:column;height:200px}"
        "#fixed-column>div{flex:0 0 calc(100% - 10px)}"
        "table{width:200px;border-spacing:0}td{padding:0}"
        "#table-math td{width:calc(75% - 10px)}#table-zero td{width:calc(0% - 10px)}"
        "</style><div class=parent><div id=mixed></div><div id=nested></div>"
        "<div id=vars></div><div id=fallback></div><div id=indent><span id=indented>x</span></div>"
        "<div id=pad></div><div id=font>font</div><div id=positive></div>"
        "<div id=automatic><div></div></div><div id=fixed><div id=fixed-child></div></div>"
        "<div id=auto-column><div><p></p></div></div>"
        "<div id=fixed-column><div id=fixed-flex></div></div></div>"
        "<table id=table-math><tr><td id=first-cell>x</td><td id=second-cell>y</td></tr></table>"
        "<table id=table-zero><tr><td>x</td><td>y</td></tr></table>"
        "<h1 id=headline>headline</h1><section id=hero></section>";
    // Exercise auto encoding sniffing too: reaching EOF or its 1024-byte
    // boundary while scanning attributes must terminate rather than restart.
    for (const unsigned count : {8u, 1024u, 2048u})
    {
        estring incomplete("<div data-long='" + std::string(count, 'x'));
        encoding_sniffing_algorithm(incomplete);
        assert(incomplete.encoding != encoding::null);
    }
    auto document = document::createFromString(html, &container, master_css);
    assert(document && document->root());
    document->render(1010);
    auto find = [&](const char *selector) { auto node = document->root()->select_one(selector); assert(node); return node; };
    font_metrics metrics{};
    metrics.font_size = 20;
    metrics.x_height = metrics.ch_width = 10;
    auto evaluate = [&](const std::string &text) { return document->to_pixels(length(text), metrics, 400); };
    near(evaluate("calc(100vh - 64px)"), 600);
    near(evaluate("calc(100svh - 64px)"), 600);
    near(evaluate("calc(100dvh - 64px)"), 600);
    near(evaluate("calc(100lvh - 64px)"), 600);
    near(evaluate("min(100svw, 100lvw, 100dvw)"), 1010);
    near(evaluate("min(2em, 50px)"), 40);
    near(evaluate("max(10px, 2ex)"), 20);
    near(evaluate("clamp(40px,4.1vw,66px)"), 41.41f);
    near(evaluate("clamp(80px,30px,40px)"), 80);
    near(evaluate("calc((100% - 40px) / 2)"), 180);
    auto deferred = length("calc(50% - 1em)");
    document->cvt_units(deferred, metrics, 0);
    assert(deferred.has_percentage() && deferred.units() == css_units_percentage && deferred.is_expression());
    near(deferred.calc_percent(400), 180);
    near(deferred.calc_percent(800), 380);
    css_length copy = deferred;
    deferred.set_value(7, css_units_px);
    near(copy.calc_percent(400), 180);
    near(deferred.calc_percent(400), 7);
    copy.predef(0);
    assert(!copy.is_expression() && !copy.has_percentage());
    near(copy.calc_percent(400), 0);
    near(find("#vars")->get_placement().width, 20);
    near(find("#fallback")->get_placement().width, 25, "var fallback");
    near(find("#indented")->children().front()->get_placement().x - find("#indent")->get_placement().x, 25, "text indent");
    near(find("#mixed")->get_placement().width, 180);
    near(find("#nested")->get_placement().width, 340);
    near(find("#pad")->css().get_padding().left.calc_percent(400), 60.6f);
    near(find("#headline")->css().get_font_size(), 41.41f);
    near(find("#font")->css().get_font_size(), 24);
    near(find("#hero")->get_placement().height, 600);
    near(find("#positive")->get_placement().width, 0);
    near(find("#automatic")->get_placement().height, 30);
    near(find("#fixed-child")->get_placement().height, 130);
    near(find("#auto-column")->get_placement().height, 30);
    near(find("#fixed-flex")->get_placement().height, 190);
    near(find("#table-math")->get_placement().width, 200);
    near(find("#first-cell")->get_placement().width, 100);
    near(find("#second-cell")->get_placement().width, 100);
    assert(std::isfinite(find("#table-zero")->get_placement().width));
    std::puts("CSS math parser, types, deferred percentages, viewport/font/layout checks passed");
}
