#include "browser_parser_memory.h"
#include <litehtml.h>
#include <litehtml/css_grid.h>
#include <litehtml/css_parser.h>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>

class GridParserContainer final : public litehtml::document_container
{
public:
    int viewport_width = 1000, viewport_height = 600;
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
    void get_viewport(litehtml::position &position) const override { position = litehtml::position(0, 0, viewport_width, viewport_height); }
    litehtml::element::ptr create_element(const char *, const litehtml::string_map &,
                                         const std::shared_ptr<litehtml::document> &) override { return nullptr; }
    void get_media_features(litehtml::media_features &features) const override
    {
        features = {};
        features.type = litehtml::media_type_screen;
        features.width = features.device_width = viewport_width;
        features.height = features.device_height = viewport_height;
        features.color = 8;
        features.resolution = 96;
    }
    void get_language(litehtml::string &language, litehtml::string &culture) const override
    {
        language = "en";
        culture = "US";
    }
};


static litehtml::css_token_vector tokens(const std::string &source)
{
    return litehtml::normalize(source, litehtml::f_componentize | litehtml::f_remove_whitespace);
}

static void near(float actual, float expected)
{
    if (std::fabs(actual - expected) > .02f)
    {
        std::fprintf(stderr, "expected %.3f, got %.3f\n", expected, actual);
        std::abort();
    }
}

int main()
{
    using namespace litehtml;
    grid_track_list list;
    assert(parse_grid_track_list(tokens("repeat(3,minmax(0,1fr))"), list));
    assert(list.tracks.size() == 3 && list.auto_repeat == grid_repeat_none);
    assert(list.tracks[0].min.kind == grid_breadth_length);
    near(list.tracks[0].min.value.val(), 0);
    near(list.tracks[0].max.factor, 1);
    assert(parse_grid_track_list(tokens(".9fr 1.1fr"), list));
    assert(list.tracks[0].min.kind == grid_breadth_auto && list.tracks[0].max.kind == grid_breadth_flex);
    near(list.tracks[1].max.factor, 1.1f);
    assert(parse_grid_track_list(tokens("20px repeat(auto-fit,minmax(160px,1fr) 30px) 40px"), list));
    assert(list.tracks.size() == 4 && list.auto_repeat == grid_repeat_auto_fit);
    assert(list.repeat_start == 1 && list.repeat_length == 2);
    assert(parse_grid_track_list(tokens("repeat(auto-fill,minmax(auto,100px))"), list));
    assert(list.auto_repeat == grid_repeat_auto_fill);
    assert(parse_grid_track_list(tokens("repeat(256,1fr)"), list) && list.tracks.size() == 256);
    const auto preserved = list.tracks.size();
    for (const char *invalid : {"repeat(257,1fr)", "repeat(0,1fr)", "repeat(-1,1fr)",
         "repeat(2.0,1fr)", "repeat(2,repeat(2,1fr))", "repeat(auto-fit,1fr)",
         "repeat(auto-fit,minmax(auto,1fr))", "repeat(auto-fit,100px) 1fr",
         "repeat(auto-fit,100px) repeat(auto-fill,100px)", "minmax(1fr,2fr)",
         "minmax(10px,)", "minmax(1px,2px,3px)", "-1fr", "1e400fr", "1px garbage",
         "[name] 1fr", "subgrid", "masonry", "fit-content(100px)", "\"area\"", ""})
    {
        assert(!parse_grid_track_list(tokens(invalid), list));
        assert(list.tracks.size() == preserved);
    }
    assert(parse_grid_track_list(tokens("none"), list) && list.tracks.empty());
    grid_track_vector implicit;
    assert(parse_grid_auto_tracks(tokens("20px auto minmax(0,2fr)"), implicit) && implicit.size() == 3);
    assert(!parse_grid_auto_tracks(tokens("none"), implicit));
    assert(!parse_grid_auto_tracks(tokens("repeat(2,1fr)"), implicit));
    std::string deep = "1px";
    for (unsigned i = 0; i < 18; ++i) deep = "calc(" + deep + ")";
    assert(!parse_grid_track_list(tokens(deep), list));
    grid_line placement[2];
    assert(parse_grid_placement(tokens("1 / -1"), placement));
    assert(placement[0].kind == grid_line_number && placement[0].value == 1);
    assert(placement[1].value == -1);
    assert(parse_grid_placement(tokens("span 2 / 4"), placement) && placement[0].kind == grid_line_span);
    assert(parse_grid_placement(tokens("2 span"), placement) && placement[1].kind == grid_line_auto);
    for (const char *invalid : {"0", "257", "-257", "span 0", "span -1", "span 257", "1 / 2 / 3", "/ 2", "1 /", "named"})
        assert(!parse_grid_placement(tokens(invalid), placement));
    css_length gaps[2];
    assert(parse_grid_gap(tokens("normal clamp(5px,2vw,20px)"), gaps));
    assert(gaps[0].val() == 0 && gaps[1].is_expression());
    assert(!parse_grid_gap(tokens("10px -1px"), gaps));
    assert(!parse_grid_gap(tokens("10px 20px 30px"), gaps));
    grid_auto_flow flow;
    assert(parse_grid_flow(tokens("dense column"), flow) && int(flow) == (grid_flow_dense | grid_flow_column));
    assert(!parse_grid_flow(tokens("row column"), flow));
    assert(!parse_grid_flow(tokens("dense dense"), flow));
    grid_alignment alignment;
    assert(parse_grid_alignment(tokens("center"), alignment, false) && alignment == grid_align_center);
    assert(!parse_grid_alignment(tokens("auto"), alignment, false));

    GridParserContainer container;
    BrowserParserScope scope;
    estring html("<style>body{margin:0}#grid{display:grid;font-size:20px;--g:12px 1em;"
        "grid-template-columns:repeat(2,minmax(0,1fr)) minmax(2em,3fr);grid-template-rows:30px auto;"
        "grid-auto-columns:1em 2fr;grid-auto-rows:minmax(2ex,auto);gap:var(--g);"
        "column-gap:calc(10% + 5px);align-items:start;justify-items:center;grid-auto-flow:column dense}"
        "#item{display:inline-grid;--where:1 / -1;grid-column:var(--where);grid-column-start:3;"
        "grid-row:2 / -1;justify-self:end;align-self:center}"
        "#bad{display:inline-block;float:left;--bad:10px -1px;gap:8px;gap:var(--bad);row-gap:9px;"
        "--badrow:span 0 / 2;grid-row:2 / 4;grid-row:var(--badrow);grid-row-end:6}"
        "#important{--g:11px 13px;gap:var(--g)!important;row-gap:3px;"
        "--where:2 / -2;grid-column:var(--where)!important;grid-column-start:7}"
        "#decor{text-decoration:underline}#decor-grid{display:inline-grid}"
        "#outside{display:inline-grid}#flex{display:flex}#flex>div{display:inline-grid}"
        "@media(max-width:700px){#grid{grid-template-columns:1fr;gap:clamp(5px,1vw,20px)}}"
        "</style><div id=grid><span id=item>item</span><span id=bad>bad</span>"
        "<span id=important>important</span></div><div id=outside>outside</div>"
        "<div id=flex><div id=flex-grid></div></div>"
        "<div id=decor><span id=decor-grid>decoration barrier</span></div>");
    html.encoding = encoding::utf_8;
    html.confidence = confidence::certain;
    auto document = document::createFromString(html, &container, master_css);
    assert(document && document->root());
    auto find = [&](const char *selector) { auto node = document->root()->select_one(selector); assert(node); return node; };
    auto grid = find("#grid");
    const auto &css = grid->css();
    assert(css.get_display() == display_grid && css.get_grid_template_columns().tracks.size() == 3);
    near(css.get_grid_template_columns().tracks[2].min.value.calc_percent(400), 40);
    near(css.get_grid_auto_columns()[0].min.value.val(), 20);
    near(css.get_grid_auto_rows()[0].min.value.val(), 20);
    near(css.get_row_gap().calc_percent(400), 12);
    near(css.get_column_gap().calc_percent(400), 45);
    assert(css.get_column_gap().has_percentage());
    assert(css.get_grid_align_items() == grid_align_start && css.get_grid_justify_items() == grid_align_center);
    assert(int(css.get_grid_auto_flow()) == (grid_flow_column | grid_flow_dense));
    assert(find("#item")->css().get_display() == display_grid);
    assert(find("#bad")->css().get_display() == display_block);
    assert(find("#bad")->css().get_float() == float_none);
    assert(find("#decor")->css().get_text_decoration_line() != text_decoration_line_none);
    assert(find("#decor-grid")->css().get_text_decoration_line() == text_decoration_line_none);
    assert(find("#outside")->css().get_display() == display_inline_grid);
    assert(find("#flex-grid")->css().get_display() == display_grid);
    const auto &item = find("#item")->css();
    assert(item.get_grid_column_start().value == 3 && item.get_grid_column_end().value == -1);
    assert(item.get_grid_row_start().value == 2 && item.get_grid_row_end().value == -1);
    assert(item.get_grid_justify_self() == grid_align_end && item.get_grid_align_self() == grid_align_center);
    near(find("#bad")->css().get_row_gap().val(), 9);
    near(find("#bad")->css().get_column_gap().val(), 0);
    assert(find("#bad")->css().get_grid_row_start().kind == grid_line_auto);
    assert(find("#bad")->css().get_grid_row_end().value == 6);
    near(find("#important")->css().get_row_gap().val(), 11);
    near(find("#important")->css().get_column_gap().val(), 13);
    assert(find("#important")->css().get_grid_column_start().value == 2);
    container.viewport_width = 600;
    document->rebuild();
    assert(document->root()->select_one("#grid") == grid);
    assert(grid->css().get_grid_template_columns().tracks.size() == 1);
    near(grid->css().get_row_gap().val(), 6);
    near(grid->css().get_column_gap().val(), 6);
    std::puts("Grid grammar, budgets, computed units, var cascade, blockification and responsive styles passed");
}
