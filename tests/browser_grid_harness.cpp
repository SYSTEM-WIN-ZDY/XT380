#include "browser_parser_memory.h"
#include <litehtml.h>
#include <litehtml/render_item.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

class GridContainer final : public litehtml::document_container
{
public:
    int viewport_width = 800;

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
    void get_viewport(litehtml::position &position) const override { position = litehtml::position(0, 0, viewport_width, 600); }
    litehtml::element::ptr create_element(const char *tag, const litehtml::string_map &,
                                         const std::shared_ptr<litehtml::document> &document) override
    {
        return nullptr;
    }
    void get_media_features(litehtml::media_features &features) const override
    {
        features = {};
        features.type = litehtml::media_type_screen;
        features.width = features.device_width = viewport_width;
        features.height = features.device_height = 600;
        features.color = 8;
        features.resolution = 96;
    }
    void get_language(litehtml::string &language, litehtml::string &culture) const override
    {
        language = "en";
        culture = "US";
    }
};


static bool near(float actual, float expected, float tolerance = .1f)
{
    if (actual < expected - tolerance || actual > expected + tolerance)
    {
        std::fprintf(stderr, "actual %g expected %g\n", actual, expected);
        return false;
    }
    return true;
}

static litehtml::document::ptr parse(GridContainer &container, const std::string &css, const std::string &body)
{
    BrowserParserScope scope;
    auto document = litehtml::document::createFromString("<style>body{margin:0}*{box-sizing:border-box}" + css +
        "</style>" + body, &container, litehtml::master_css);
    assert(document && document->root());
    document->render(container.viewport_width);
    return document;
}

static litehtml::position box(const litehtml::document::ptr &document, const char *selector)
{
    auto element = document->root()->select_one(selector);
    assert(element && element->get_render_item());
    return element->get_placement();
}

static void basic_tracks(GridContainer &container)
{
    auto document = parse(container,
        "#g{display:grid;width:600px;grid-template-columns:repeat(2,minmax(0,1fr));gap:20px}"
        "#a{height:40px}#b{height:70px}#c{height:30px}",
        "<div id=g><div id=a></div><div id=b></div><div id=c></div></div>");
    assert(near(box(document,"#a").width,290) && near(box(document,"#b").x,310));
    assert(near(box(document,"#c").y,90) && near(box(document,"#g").height,120));
    document = parse(container, "#g{display:grid;width:600px;grid-template-columns:1fr 2fr}#g>*{height:20px}",
        "<div id=g><div id=a></div><div id=b></div></div>");
    assert(near(box(document,"#a").width,200) && near(box(document,"#b").width,400));
    document = parse(container, "#g{display:grid;width:600px;grid-template-columns:88px minmax(0,1fr);gap:20px}",
        "<div id=g><div id=a></div><div id=b></div></div>");
    assert(near(box(document,"#a").width,88) && near(box(document,"#b").width,492));
    document = parse(container, "#g{display:grid;width:300px;grid-template-columns:auto 1fr}#g>*{height:20px}",
        "<div id=g><div id=a>abcdefghij</div><div id=b>x</div></div>");
    assert(near(box(document,"#a").width,80) && near(box(document,"#b").width,220));
    document = parse(container, "#g{display:grid;width:300px;grid-template-columns:repeat(2,minmax(0,1fr));gap:10px}",
        "<div id=g><div id=a>abcdefghijklmnopqrstuvwxyz</div><div id=b>x</div></div>");
    assert(near(box(document,"#a").width,145) && near(box(document,"#b").x,155));
    document = parse(container,
        "#g{display:grid;width:600px;grid-template-columns:1fr 1fr}#g>*{min-width:75%;height:20px}",
        "<div id=g><div id=a></div><div id=b></div></div>");
    assert(near(box(document,"#a").width,300) && near(box(document,"#b").x,300));
    document = parse(container,
        "#g{display:grid;width:300px;grid-template-columns:auto 1fr}#a{padding:10%}",
        "<div id=g><div id=a>abc def</div><div id=b></div></div>");
    const auto padded = document->root()->select_one("#a")->get_render_item();
    assert(near(padded->width(),56) && near(padded->padding_left(),5.6f));
    document = parse(container,"#g{display:grid;width:100px;grid-template-columns:auto auto}",
        "<div id=g><div id=a>a a a a a</div><div id=b>a a a a a</div></div>");
    assert(near(box(document,"#a").width,50) && near(box(document,"#b").width,50));
}

static void placement_and_flow(GridContainer &container)
{
    auto document = parse(container,
        "#g{display:grid;width:620px;grid-template-columns:repeat(3,minmax(0,1fr));gap:10px}"
        "#g>*{height:20px}#a{grid-column:1 / -1;height:30px}#c{grid-column:span 2}",
        "<div id=g><div id=a></div><div id=b></div><div id=c></div><div id=d></div></div>");
    assert(near(box(document,"#a").width,620));
    assert(near(box(document,"#b").y,40) && near(box(document,"#c").x,210));
    assert(near(box(document,"#c").width,410) && near(box(document,"#d").y,70));
    document = parse(container,
        "#g{display:grid;width:240px;grid-template-columns:100px;grid-template-rows:repeat(2,40px);"
        "grid-auto-columns:100px;grid-auto-flow:column;gap:5px 10px}#g>*{height:20px}",
        "<div id=g><div id=a></div><div id=b></div><div id=c></div><div id=d></div></div>");
    assert(near(box(document,"#b").y,45) && near(box(document,"#c").x,110));
    assert(near(box(document,"#d").x,110) && near(box(document,"#d").y,45));
    const std::string children = "<div id=g><div id=a></div><div id=b></div><div id=c></div></div>";
    const std::string css = "#g{display:grid;width:300px;grid-template-columns:repeat(3,100px);grid-auto-rows:20px}"
        "#a,#b{grid-column:span 2}";
    document = parse(container,css,children);
    assert(near(box(document,"#c").y,20) && near(box(document,"#c").x,200));
    document = parse(container,css+"#g{grid-auto-flow:row dense}",children);
    assert(near(box(document,"#c").y,0) && near(box(document,"#c").x,200));
    document = parse(container,
        "#g{display:grid;width:300px;grid-template-columns:repeat(2,minmax(0,1fr));grid-auto-columns:50px;gap:10px}"
        "#a{grid-column:-4 / -3;height:20px}#b{grid-column:1 / 2;height:20px}",
        "<div id=g><div id=a></div><div id=b></div></div>");
    assert(near(box(document,"#a").width,50) && near(box(document,"#b").x,60));
    document = parse(container,
        "#g{display:grid;grid-template-columns:repeat(5,50px);grid-auto-rows:20px}"
        "#fixed{grid-row:1;grid-column:2}#a{grid-row:1;grid-column:span 2}#b{grid-row:1}",
        "<div id=g><div id=fixed></div><div id=a></div><div id=b></div></div>");
    assert(near(box(document,"#a").x,100) && near(box(document,"#b").x,200));
}

static void automatic_repeat(GridContainer &container)
{
    const std::string children = "<div id=g><div id=a></div><div id=b></div></div>";
    auto document = parse(container,
        "#g{display:grid;width:600px;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:20px}#g>*{height:30px}", children);
    assert(near(box(document,"#a").width,290) && near(box(document,"#b").x,310));
    document = parse(container,
        "#g{display:grid;width:600px;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:20px}"
        "#a{grid-column:1}#b{grid-column:3}", children);
    assert(near(box(document,"#a").width,290) && near(box(document,"#b").x,310));
    document = parse(container,
        "#g{display:grid;width:600px;grid-template-columns:repeat(auto-fill,minmax(180px,1fr));gap:20px}#g>*{height:30px}",children);
    assert(near(box(document,"#a").width,560.f/3) && near(box(document,"#b").x,620.f/3));
    container.viewport_width = 300;
    document = parse(container,
        "#g{display:grid;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:20px}#g>*{height:30px}",children);
    assert(near(box(document,"#a").width,300) && near(box(document,"#b").y,50));
    container.viewport_width = 800;
    document = parse(container,
        "#g{display:grid;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:20px}#g>*{height:30px}",children);
    assert(near(box(document,"#a").width,390) && near(box(document,"#b").x,410));
    document = parse(container,
        "#g{display:grid;width:620px;grid-template-columns:repeat(3,1fr);gap:10px}#g>*{height:20px}"
        "@media(max-width:640px){#g{grid-template-columns:1fr;width:100%}}",children);
    assert(near(box(document,"#b").x,210));
    container.viewport_width = 400;
    document->media_changed();
    document->render(400);
    assert(near(box(document,"#a").width,400) && near(box(document,"#b").y,30));
    container.viewport_width = 800;
}

static void alignment_and_nested(GridContainer &container)
{
    auto document = parse(container,
        "#g{display:grid;width:300px;grid-template-columns:1fr;grid-template-rows:80px;align-items:center;justify-items:center}"
        "#a{width:40px;height:20px}","<div id=g><div id=a></div></div>");
    assert(near(box(document,"#a").x,130) && near(box(document,"#a").y,30));
    document = parse(container,
        "#g{display:grid;width:300px;grid-template-columns:1fr;grid-template-rows:80px}#a{width:40px;height:20px;margin:auto}",
        "<div id=g><div id=a></div></div>");
    assert(near(box(document,"#a").x,130) && near(box(document,"#a").y,30));
    document = parse(container,
        "#g{display:grid;width:400px;grid-template-columns:1fr 1fr;gap:20px}#inner{display:grid;grid-template-columns:1fr 1fr;gap:10px}"
        "#inner>*{height:20px}#other{height:50px}#abs{position:absolute;width:900px;height:900px}",
        "<div id=g><div id=inner><div id=a></div><div id=b></div></div><div id=other></div><div id=abs></div></div>");
    assert(near(box(document,"#inner").width,190) && near(box(document,"#a").width,90));
    assert(near(box(document,"#b").x,100) && near(box(document,"#g").height,50));
    document = parse(container,"#g{display:grid;width:200px;grid-template-columns:1fr 1fr;gap:10px}",
        "<div id=g>hello<div id=a>world</div></div>");
    assert(near(box(document,"#a").x,105));
    document = parse(container,
        "#g{display:grid;width:300px;grid-template-columns:1fr;grid-template-rows:100px}"
        "#a{padding:10%;height:50%}", "<div id=g><div id=a></div></div>");
    const auto item = document->root()->select_one("#a")->get_render_item();
    assert(near(item->width(),300) && near(item->height(),60));
    assert(near(item->padding_left(),30) && near(item->padding_right(),30));
    document = parse(container,
        "#g{display:grid;width:300px;grid-template-columns:1fr;grid-template-rows:100px}"
        "#a{height:50%;align-self:start}", "<div id=g><div id=a></div></div>");
    assert(near(box(document,"#a").height,50));
    document = parse(container,
        "#g{display:grid;width:300px;grid-template-columns:1fr;justify-items:center}",
        "<div id=g><div id=a>abc</div></div>");
    assert(near(box(document,"#a").width,24) && near(box(document,"#a").x,138));
    document = parse(container,
        "#g{display:grid;width:300px;grid-template-columns:auto 1fr}#inner{display:grid}",
        "<div id=g><div id=inner>abc def</div><div id=a>x</div></div>");
    assert(near(box(document,"#inner").width,56) && near(box(document,"#a").x,56));
    document = parse(container,
        "#g{display:grid;width:200px;grid-template-columns:1fr}"
        "#a,#b{grid-column:1;grid-row:1;height:40px}#a{order:2}#b{order:1}",
        "<div id=g><a id=a>A</a><a id=b>B</a></div>");
    const auto hit = document->root_render()->get_element_by_point(100,20,100,20,{});
    assert(hit && std::string(hit->get_attr("id", "")) == "a");
}

static void bounded_fallback(GridContainer &container)
{
    std::string children = "<div id=g>";
    for (unsigned i = 0; i < 512; ++i)
        children += "<div id=n" + std::to_string(i) + "></div>";
    children += "</div>";
    const auto document = parse(container,
        "#g{display:grid;width:256px;grid-template-columns:repeat(256,1px);grid-template-rows:repeat(256,1px)}"
        "#g>*{grid-column:1/-1;grid-row:1/-1;height:1px}", children);
    // More than one million explicit occupancy writes use ordinary flow rather
    // than hanging, allocating an unbounded matrix or dropping later DOM items.
    assert(near(box(document,"#n511").y,511) && near(box(document,"#g").height,512));
}

int main()
{
    GridContainer container;
    basic_tracks(container);
    placement_and_flow(container);
    automatic_repeat(container);
    alignment_and_nested(container);
    bounded_fallback(container);
    std::puts("CSS Grid: tracks, intrinsic sizing, placement/spans, implicit flow, repeat, alignment and responsive layout PASS");
    return 0;
}
