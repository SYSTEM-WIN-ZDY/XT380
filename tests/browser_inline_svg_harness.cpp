#include "browser_inline_svg.h"
#include "browser_image_decode.h"
#include "browser_parser_memory.h"
#include <litehtml.h>

#include <cassert>
#include <cstdio>
#include <cstring>
#include <stdexcept>

class SvgContainer final : public litehtml::document_container
{
public:
    bool throw_on_element = false;
    unsigned resource_reads = 0, paints = 0;
    std::string last_uri;
    BrowserDecodedImage painted;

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
    void load_image(const char *, const char *, bool) override { ++resource_reads; }
    void get_image_size(const char *, const char *, litehtml::size &size) override { size = {}; }
    void draw_image(litehtml::uint_ptr, const litehtml::background_layer &, const std::string &uri,
                    const std::string &) override
    {
        ++paints;
        last_uri = uri;
        assert(uri.compare(0, 19, "data:image/svg+xml,") == 0);
        std::string source;
        auto digit = [](char ch) { return ch <= '9' ? ch - '0' : ch - 'A' + 10; };
        for (std::size_t i = 19; i < uri.size(); ++i)
        {
            if (uri[i] == '%')
            { source += static_cast<char>((digit(uri[i + 1]) << 4) | digit(uri[i + 2])); i += 2; }
            else source += uri[i];
        }
        std::string error;
        assert(browser_decode_image(source, "image/svg+xml", painted, error));
    }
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
    void get_viewport(litehtml::position &position) const override { position = litehtml::position(0, 0, 800, 600); }
    litehtml::element::ptr create_element(const char *tag, const litehtml::string_map &,
                                         const std::shared_ptr<litehtml::document> &document) override
    {
        if (std::strcmp(tag, "svg") == 0) return std::make_shared<BrowserInlineSvgElement>(document);
        return nullptr;
    }
    void get_media_features(litehtml::media_features &features) const override
    {
        features = {};
        features.type = litehtml::media_type_screen;
        features.width = features.device_width = 800;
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



static litehtml::document::ptr parse_svg(SvgContainer &container, const std::string &html)
{
    BrowserParserScope scope;
    auto document = litehtml::document::createFromString(html, &container, litehtml::master_css);
    assert(document && document->root());
    document->render(800);
    return document;
}

static std::shared_ptr<BrowserInlineSvgElement> svg_element(const litehtml::document::ptr &document)
{
    auto svg = std::dynamic_pointer_cast<BrowserInlineSvgElement>(document->root()->select_one("svg"));
    assert(svg);
    return svg;
}

int main()
{
    SvgContainer container;
    const std::string icon = "<svg width='15' height='15' viewBox='0 0 15 15'>"
        "<rect width='15' height='15' fill='currentColor'/></svg>";
    auto document = parse_svg(container, "<style>a{display:inline-block;height:36px;color:#2277cc}"
        "span{display:none}svg{display:inline;width:20px;height:20px}</style>"
        "<a id='next'><span>Next</span>" + icon + "</a>");
    auto svg = svg_element(document);
    auto anchor = document->root()->select_one("#next");
    assert(svg->is_replaced() && svg->children().size() == 1);
    assert(svg->get_placement().width == 20 && svg->get_placement().height == 20);
    assert(anchor->get_placement().width == 20 && anchor->get_placement().height == 36);
    const auto source = svg->source_for_size(20, 20);
    assert(source.find("viewBox=\"0 0 15 15\"") != std::string::npos);
    assert(source.find("fill=\"#2277cc\"") != std::string::npos);
    document->draw(1, 0, 0, nullptr);
    assert(container.paints == 1 && container.resource_reads == 0);
    assert(container.painted.width == 20 && container.painted.height == 20);
    const auto pixel = container.painted.pixels[10 * 20 + 10];
    assert(pixel.Red == 0x22 && pixel.Green == 0x77 && pixel.Blue == 0xcc && pixel.Alpha == 255);
    const auto first_uri = container.last_uri;

    svg->set_attr("style", "width:30px;height:12px;color:#cc3311");
    document->rebuild(); document->render(800); document->draw(1, 0, 0, nullptr);
    assert(container.paints == 2 && container.last_uri != first_uri);
    assert(container.painted.width == 30 && container.painted.height == 12);
    const auto changed = container.painted.pixels[6 * 30 + 15];
    assert(changed.Red == 0xcc && changed.Green == 0x33 && changed.Blue == 0x11 && changed.Alpha == 255);
    svg->children().front()->set_attr("fill", "#11aa22");
    document->rebuild(); document->render(800); document->draw(1, 0, 0, nullptr);
    assert(container.painted.pixels[6 * 30 + 15].Green == 0xaa);

    auto ratio = parse_svg(container, "<svg width='40' viewBox='0 0 20 10'><rect width='20' height='10'/></svg>");
    assert(svg_element(ratio)->get_placement().width == 40 && svg_element(ratio)->get_placement().height == 20);
    auto absent = parse_svg(container, "<svg><rect width='300' height='150'/></svg>");
    assert(svg_element(absent)->get_placement().width == 300 && svg_element(absent)->get_placement().height == 150);
    auto translucent = parse_svg(container, "<svg width='15' height='15' style='color:#2277cc'>"
        "<rect width='15' height='15' fill='currentColor' fill-opacity='.5'/></svg>");
    translucent->draw(1, 0, 0, nullptr);
    const auto half = container.painted.pixels[7 * 15 + 7];
    std::fprintf(stderr, "inline SVG half-opacity pixel: %u,%u,%u,%u\n",
                 half.Red, half.Green, half.Blue, half.Alpha);
    assert(half.Red >= 0x20 && half.Red <= 0x24 && half.Green >= 0x75 && half.Green <= 0x79 &&
           half.Blue >= 0xca && half.Blue <= 0xce && half.Alpha >= 126 && half.Alpha <= 129);
    auto foreign = parse_svg(container, "<svg width='15' height='15'><g><foreignObject>"
        "<img src='https://invalid.test/never-fetch.png'></foreignObject></g>"
        "<image href='https://invalid.test/never-fetch.svg'/><script>alert(1)</script>"
        "<rect width='15' height='15'/></svg>");
    assert(container.resource_reads == 0);
    const auto safe = svg_element(foreign)->source_for_size(15, 15);
    assert(safe.find("invalid.test") == std::string::npos && safe.find("script") == std::string::npos);
    assert(svg_element(foreign)->children().size() >= 3); // DOM was preserved.
    assert(svg_element(foreign)->source_for_size(0, 15).empty());
    assert(svg_element(foreign)->source_for_size(5000, 15).empty());
    assert(svg_element(foreign)->source_for_size(4096, 4096).empty());
    svg_element(foreign)->set_attr("aria-label", "quote\" & less<");
    const auto escaped = svg_element(foreign)->source_for_size(15, 15);
    assert(escaped.find("quote&quot; &amp; less&lt;") != std::string::npos);
    const std::string oversized(130 * 1024, '0');
    svg_element(foreign)->children().back()->set_attr("d", oversized.c_str());
    assert(svg_element(foreign)->source_for_size(15, 15).empty());
    auto many = parse_svg(container, "<svg width='15' height='15'>" + std::string(1, ' ') + "</svg>");
    for (unsigned i = 0; i < 4096; ++i) many->root()->select_one("svg")->appendChild(many->create_element("g", {}));
    assert(svg_element(many)->source_for_size(15, 15).empty());
    std::puts("inline SVG replaced layout, live DOM/color, real raster pixels and bounded isolation: PASS");
}
