#include "browser_parser_memory.h"
#include "browser_html_scripts.h"

#include <litehtml.h>
#include <gumbo.h>
#include <cassert>
#include <cstring>
#include <stdexcept>

// Drawing is intentionally inert: the real parser, DOM ownership, CSS and
// layout run under ASan/UBSan, including accesses after Gumbo is destroyed.
class TestContainer final : public litehtml::document_container
{
public:
    bool throw_on_element = false;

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
    void get_viewport(litehtml::position &position) const override { position = litehtml::position(0, 0, 800, 600); }
    litehtml::element::ptr create_element(const char *, const litehtml::string_map &,
                                         const std::shared_ptr<litehtml::document> &) override
    {
        if (throw_on_element) throw std::runtime_error("injected conversion failure");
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

static void inert_deallocator(void *, void *) {}

int main()
{
    const auto baseline = browser_parser_live_allocations();
    const std::string script_html =
        "<html><head><title><script>title</script></title><base href='/first?a=1&amp;b=2'>"
        "<base href='/second'></head><body><!-- <script>comment</script> -->"
        "<textarea><script>textarea</script></textarea><template><script>template</script></template>"
        "<noscript><script>noscript</script></noscript><div data-value=\"<script>attribute</script>\"></div>"
        "<ScRiPt type='text/javascript' src='/real?a=1&amp;b=2' AsYnC='false' DEFER>first()</sCrIpT>"
        "<script>second()</script></body></html>";
    const auto scripts = browser_html_scripts(script_html);
    assert(browser_parser_live_allocations() == baseline);
    assert(scripts.scripts.size() == 2 && scripts.has_base && scripts.base_href == "/first?a=1&b=2");
    assert(scripts.scripts[0].type == "text/javascript" && scripts.scripts[0].src == "/real?a=1&b=2");
    assert(scripts.scripts[0].async && scripts.scripts[0].defer);
    assert(!scripts.scripts[1].async && !scripts.scripts[1].defer);
    assert(script_html.substr(scripts.scripts[0].content_begin,
                              scripts.scripts[0].content_end - scripts.scripts[0].content_begin) == "first()");
    assert(script_html.substr(scripts.scripts[1].content_begin,
                              scripts.scripts[1].content_end - scripts.scripts[1].content_begin) == "second()");
    const auto stylesheet_links = browser_html_scripts(
        "<html><head><title><link rel=stylesheet href=title.css></title>"
        "<template><base href='/template/'><link rel=stylesheet href=template-head.css></template>"
        "<base href='/assets/'><link REL='alternate\tSTYLESHEET\n' HREF='one.css?a=1&amp;b=2'>"
        "<link rel='\fstylesheet\r' href='two.css'>"
        "<link rel=stylesheet href=disabled.css disabled='false'>"
        "<link rel=stylesheet><link rel=stylesheet href=''>"
        "<link rel='xstylesheet stylesheetx' href=substring.css>"
        "<link rel='stylesheet&#xB;next' href=vertical-tab.css>"
        "<link rel='stylesheet&#xA0;next' href=nbsp.css>"
        "<link rel=preload href=preload.css></head><body>"
        "<!-- <link rel=stylesheet href=comment.css> -->"
        "<textarea><link rel=stylesheet href=textarea.css></textarea>"
        "<template><link rel=stylesheet href=template-body.css></template>"
        "<noscript><link rel=stylesheet href=noscript.css></noscript>"
        "<script>let text='<link rel=stylesheet href=script.css>';</script>"
        "<svg><link rel=stylesheet href=svg.css></svg>"
        "<div data-value='<link rel=stylesheet href=attribute.css>'></div>"
        "<div inert><link rel=stylesheet href=inert-interactive.css></div>"
        "<link rel=stylesheet href=last.css></body></html>");
    assert(browser_parser_live_allocations() == baseline);
    assert(stylesheet_links.has_base && stylesheet_links.base_href == "/assets/");
    assert((stylesheet_links.stylesheets == std::vector<std::string>{
        "one.css?a=1&b=2", "two.css", "", "inert-interactive.css", "last.css"}));
    TestContainer container;
    for (int i = 0; i < 100; ++i)
    {
        BrowserParserScope parser;
        auto document = litehtml::document::createFromString(
            "<!doctype html><html><head><title>copied title</title></head><body>"
            "<custom-tag data-key='copied attribute'>retained text &amp; entities</custom-tag>"
            "<!-- comment --><table><tr><td>cell</table><b><i>misnested</b></i>"
            "<style>body{color:#123456} td{padding:2px}</style></body></html>",
            &container, litehtml::master_css);
        // Normal creation must already have freed the Gumbo tree, not just
        // postpone it until document/scope destruction.
        assert(browser_parser_live_allocations() == baseline);
        assert(document->root()->select_one("custom-tag")->get_attr("data-key") == std::string("copied attribute"));
        std::string text;
        document->root()->get_text(text);
        assert(text.find("retained text & entities") != std::string::npos);
        document->render(800);
        litehtml::position clip(0, 0, 800, 600);
        document->draw(0, 0, 0, &clip);
        document->append_children_from_string(*document->root()->select_one("body"), "<p>fragment text</p>", false);
        assert(browser_parser_live_allocations() == baseline);
        document->render(700);
    }
    assert(browser_parser_live_allocations() == baseline);

    {
        BrowserParserScope parser;
        litehtml::estring legacy(std::string(1500, ' ') +
            "<html><head><meta charset='gbk'></head><body>\xd6\xd0\xce\xc4</body></html>",
            litehtml::encoding::utf_8, litehtml::confidence::tentative);
        const auto document = litehtml::document::createFromString(legacy, &container, litehtml::master_css);
        std::string text;
        document->root()->get_text(text);
        assert(text.find("中文") != std::string::npos);
        assert(browser_parser_live_allocations() == baseline);
    }

    // An early exception during DOM conversion otherwise bypasses the
    // vendored function's normal gumbo_destroy_output call.
    try
    {
        BrowserParserScope parser;
        container.throw_on_element = true;
        litehtml::document::createFromString("<p>throw while copying nodes</p>", &container, litehtml::master_css);
        assert(false);
    }
    catch (const std::runtime_error &) {}
    assert(browser_parser_live_allocations() == baseline);

    // Scope cleanup is required even if a caller explicitly omits destroy.
    // Nested calls must also retain their original parser/fragment options.
    {
        BrowserParserScope outer;
        GumboOptions options = kGumboDefaultOptions;
        options.deallocator = inert_deallocator;
        const char *html = "<table><tr><td>outer</table>";
        GumboOutput *first = gumbo_parse_with_options(&options, html, std::strlen(html));
        assert(first != nullptr);
        const auto outer_live = browser_parser_live_allocations();
        assert(outer_live > baseline);
        {
            BrowserParserScope inner;
            options.fragment_context = GUMBO_TAG_BODY;
            const char *fragment = "<p>inner</p>";
            const auto *inner_output = gumbo_parse_with_options(&options, fragment, std::strlen(fragment));
            assert(inner_output != nullptr);
            assert(inner_output->root->v.element.children.length == 1);
            const auto *child = static_cast<const GumboNode *>(inner_output->root->v.element.children.data[0]);
            assert(child->v.element.tag == GUMBO_TAG_P);
        }
        assert(browser_parser_live_allocations() == outer_live);
        gumbo_destroy_output(&kGumboDefaultOptions, first);
        assert(browser_parser_live_allocations() == baseline);
    }
    assert(browser_parser_live_allocations() == baseline);
}
