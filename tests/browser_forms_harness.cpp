#include "browser_forms.h"
#include "browser_parser_memory.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <stdexcept>

class FormsContainer final : public litehtml::document_container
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


static litehtml::document::ptr parse(const std::string &html, FormsContainer &container)
{
    BrowserParserScope scope;
    auto document = litehtml::document::createFromString(html, &container, litehtml::master_css);
    assert(document && document->root());
    return document;
}

static std::size_t named(const browser_forms::Model &model, const char *name, std::size_t occurrence = 0)
{
    for (std::size_t i = 0; i < model.controls.size(); ++i)
        if (model.controls[i].name == name && occurrence-- == 0) return i;
    assert(false);
    return 0;
}

static std::size_t identified(const browser_forms::Model &model, const char *id)
{
    for (std::size_t i = 0; i < model.controls.size(); ++i)
        if (browser_forms::detail::attr(model.controls[i].element, "id") == id) return i;
    assert(false);
    return 0;
}

static void successful_controls(FormsContainer &container)
{
    const std::string html = R"HTML(<html><body>
<form id="search" action="//search.test/s?discard=1#top">
<input type="hidden" name="ie" value="utf-8">
<input id="query" name="wd" maxlength="40" value="original">
<input name="omit" disabled="false" value="no">
<input type="checkbox" name="checked" checked><input type="checkbox" name="unchecked" value="no">
<input type="radio" name="choice" value="a" checked><input type="radio" name="choice" value="b">
<input name="readonly" readonly value="read only">
<textarea name="message">first
second</textarea>
<select name="pick"><option value="disabled" disabled>Disabled</option><option value="chosen">Chosen</option></select>
<select multiple name="multi"><option value="one" selected>One</option><optgroup disabled>
<option value="blocked" selected>Blocked</option></optgroup><option value="two" selected>Two</option></select>
<input type="submit" id="submit" name="submit" value="Go"><input type="submit" name="other" value="Other">
<fieldset disabled><legend><input name="legend" value="keep"></legend><input name="field_omit" value="no"></fieldset>
<fieldset disabled><legend>Title</legend><legend><input name="second_legend" value="no"></legend></fieldset>
<button type="reset" id="reset">Reset</button>
</form><input form="search" name="outside" value="after">
<label for="query" id="label">Query</label>
<div id="not_form"></div><input form="not_form" name="bad" value="ignore">
<input form="missing" name="missing" value="ignore">
</body></html>)HTML";
    auto document = parse(html, container);
    browser_forms::Model model;
    model.collect(document->root());
    const auto query = named(model, "wd");
    assert(model.controls[query].kind == browser_forms::Kind::Text);
    assert(model.set_value(query, "星际工作室 +&=/?#~😀"));
    assert(std::string(model.controls[query].element->get_attr("value")) == "星际工作室 +&=/?#~😀");
    assert(model.index_of(document->root()->select_one("#label")) == query);
    const auto result = model.submit(query, "https://page.test/page?existing=1", "https://page.test/base/");
    assert(result.ok);
    assert(result.url == "https://search.test/s?ie=utf-8&wd=%E6%98%9F%E9%99%85%E5%B7%A5%E4%BD%9C%E5%AE%A4+%2B%26%3D%2F%3F%23%7E%F0%9F%98%80&checked=on&choice=a&readonly=read+only&message=first%0D%0Asecond&pick=chosen&multi=one&multi=two&submit=Go&legend=keep&outside=after#top");
    assert(model.controls[named(model, "omit")].disabled);
    assert(model.controls[named(model, "field_omit")].disabled);
    assert(model.controls[named(model, "second_legend")].disabled);
    assert(!model.controls[named(model, "legend")].disabled);
    assert(!model.controls[named(model, "bad")].form);
    assert(!model.controls[named(model, "missing")].form);
    assert(!model.set_value(named(model, "readonly"), "changed"));
    model.activate(named(model, "choice", 1));
    assert(!model.controls[named(model, "choice")].checked && model.controls[named(model, "choice", 1)].checked);
    model.activate(named(model, "checked"));
    assert(!model.controls[named(model, "checked")].checked);
    model.activate(named(model, "pick"));
    assert(model.controls[named(model, "pick")].value == "chosen");
    model.activate(identified(model, "reset"));
    assert(model.controls[query].value == "original");
    assert(model.controls[named(model, "checked")].checked);
    assert(model.controls[named(model, "choice")].checked && !model.controls[named(model, "choice", 1)].checked);
}

static void submissions_and_limits(FormsContainer &container)
{
    const auto document = parse(R"HTML(<html><body>
<form id="post" method="POST" action="/private"><input name="secret" value="secret">
<button id="postgo">Send</button><button id="getgo" name="go" value="1" formmethod="GET" formaction="../different?old=1#next">Search</button></form>
<form id="plain"><input id="plaininput" name="q"></form>
<form id="invalid" action="javascript:alert(1)"><input id="invalidinput" name="q"></form>
<form id="maxlength"><input id="maxinput" name="q" maxlength="3"><input id="negative" name="q" maxlength="-1">
<input id="readonly" readonly tabindex="-1"><input id="disabled" disabled><input id="hidden" type="hidden"></form>
<form id="disabled_submit"><input id="disabledinput" name="q"><button disabled>Disabled</button><button>Other</button></form>
<form id="long"><input id="longinput" name="q"></form>
</body></html>)HTML", container);
    browser_forms::Model model;
    model.collect(document->root());
    const auto post = model.submit(identified(model, "postgo"), "https://page.test/path", "https://page.test/base/sub/");
    assert(!post.ok && post.url.empty() && post.error.find("GET") != std::string::npos);
    const auto get = model.submit(identified(model, "getgo"), "https://page.test/path", "https://page.test/base/sub/");
    assert(get.ok && get.url == "https://page.test/base/different?secret=secret&go=1#next");
    const auto plain = model.submit(identified(model, "plaininput"), "https://page.test/path?old=1#fragment", "https://other.test/base/");
    assert(plain.ok && plain.url == "https://page.test/path?q=#fragment");
    assert(!model.submit(identified(model, "invalidinput"), "https://page.test/", "https://page.test/").ok);
    assert(!model.submit(identified(model, "disabledinput"), "https://page.test/", "https://page.test/").ok);
    const auto maximum = identified(model, "maxinput");
    assert(model.set_value(maximum, "星😀"));
    assert(!model.set_value(maximum, "星😀际"));
    assert(model.controls[maximum].value == "星😀");
    assert(!model.set_value(maximum, std::string("\xf0\x80\x80\x80", 4)));
    assert(!model.set_value(maximum, std::string("x\0y", 3)));
    assert(model.set_value(maximum, "a\r\nb"));
    assert(model.controls[maximum].value == "ab");
    assert(model.controls[identified(model, "readonly")].focusable());
    assert(model.controls[identified(model, "readonly")].tab_index == -1);
    assert(!model.controls[identified(model, "disabled")].focusable());
    assert(!model.controls[identified(model, "hidden")].focusable());
    assert(model.set_value(identified(model, "longinput"), std::string(4090, 'x')));
    const auto long_url = model.submit(identified(model, "longinput"), "https://page.test/", "https://page.test/");
    assert(!long_url.ok && long_url.url.empty());
    const auto radio_document = parse(R"HTML(<html><body><form>
<input type="radio" name="radio" value="a" checked><input type="radio" name="radio" value="b" checked>
<button type="reset" id="radio_reset">Reset</button></form></body></html>)HTML", container);
    model.collect(radio_document->root());
    assert(!model.controls[named(model, "radio")].checked);
    assert(model.controls[named(model, "radio", 1)].checked);
    model.activate(named(model, "radio"));
    assert(model.controls[named(model, "radio")].checked);
    model.activate(identified(model, "radio_reset"));
    assert(!model.controls[named(model, "radio")].checked && model.controls[named(model, "radio", 1)].checked);
}

static void snapshots(FormsContainer &container)
{
    const std::string html = R"HTML(<html><body><form id="saved">
<input id="q" name="q" value="initial"><input id="token" type="hidden" name="token" value="fresh">
<input id="password" type="password" name="password" value=""><input id="checkbox" type="checkbox" name="checked" value="old">
<select id="select" name="selection"><option value="a">A</option><option value="b">B</option></select>
<input id="ro" name="readonly" readonly value="server"><button id="go" name="go" value="old">Go</button>
</form></body></html>)HTML";
    auto document = parse(html, container);
    browser_forms::Model model;
    model.collect(document->root());
    assert(model.set_value(identified(model, "q"), "中文查询"));
    assert(model.set_value(identified(model, "password"), "secret"));
    model.activate(identified(model, "checkbox"));
    model.activate(identified(model, "select"));
    const auto state = model.save_state();
    assert(state.size() == 3);
    auto fresh = html;
    fresh.replace(fresh.find(R"(value="fresh")"), 13, R"(value="new-token")");
    fresh.replace(fresh.find(R"(value="old")"), 11, R"(value="new-checkbox")");
    auto rebuilt = parse(fresh, container);
    browser_forms::Model restored;
    restored.collect(rebuilt->root());
    restored.restore_state(state);
    assert(restored.controls[identified(restored, "q")].value == "中文查询");
    assert(restored.controls[identified(restored, "password")].value.empty());
    assert(restored.controls[identified(restored, "token")].value == "new-token");
    assert(restored.controls[identified(restored, "checkbox")].value == "new-checkbox");
    assert(restored.controls[identified(restored, "checkbox")].checked);
    assert(restored.controls[identified(restored, "select")].value == "b");
    auto stricter = fresh;
    stricter.replace(stricter.find(R"(id="q")"), 6, R"(id="q" maxlength="1")");
    auto strict_document = parse(stricter, container);
    restored.collect(strict_document->root());
    restored.restore_state(state);
    assert(restored.controls[identified(restored, "q")].value == "initial");
    auto changed_options = fresh;
    changed_options.replace(changed_options.find(R"(value="b")"), 9, R"(value="new-b")");
    auto new_options_document = parse(changed_options, container);
    restored.collect(new_options_document->root());
    restored.restore_state(state);
    assert(restored.controls[identified(restored, "select")].value == "a");
}

int main()
{
    FormsContainer container;
    successful_controls(container);
    submissions_and_limits(container);
    snapshots(container);
    std::puts("browser native forms: ownership, successful controls, UTF-8, GET, editing limits and safe snapshots PASS");
}
