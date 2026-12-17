#include "browser_js.h"
#include "browser_parser_memory.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <stdexcept>

class ModuleContainer final : public litehtml::document_container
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


static litehtml::document::ptr parse(const std::string &html, ModuleContainer &container)
{
    BrowserParserScope scope;
    auto document = litehtml::document::createFromString(html, &container, litehtml::master_css);
    assert(document && document->root());
    return document;
}

static void evaluate(BrowserScriptRuntime &runtime, const char *source)
{
    if (!runtime.evaluate(source, "host-test.js"))
    {
        std::fprintf(stderr, "%s\n", runtime.last_error().c_str());
        std::abort();
    }
}


struct ModulePage
{
    ModuleContainer container;
    litehtml::document::ptr document;
    BrowserScriptRuntime runtime;
    unsigned long long now = 1000;
    std::vector<std::string> logs;

    ModulePage()
    {
        document = parse("<!doctype html><html><head></head><body></body></html>", container);
        attach();
    }
    void attach()
    {
        BrowserScriptHost host;
        host.monotonic_ms = [&] { return now; };
        host.log = [&](const std::string &value) { logs.push_back(value); };
        runtime.attach(document, "https://modules.test/document.html", host);
        assert(runtime.active());
    }
    void tick()
    {
        runtime.pump(now++);
        runtime.pump(now++);
    }
    void provide(const BrowserScriptModuleRequest &request, const std::string &source,
                 const std::string &final_url = "")
    {
        BrowserScriptResponse response;
        response.status = 200;
        response.body = source;
        response.content_type = "text/javascript";
        response.final_url = final_url.empty() ? request.url : final_url;
        runtime.provide_module(request.token, response);
    }
};

static void graph_cycles_and_singleton()
{
    ModulePage page;
    const auto main = page.runtime.start_module(R"JS(
      import {value,inc} from './counter.js';
      import {value as same} from './sub/../counter.js';
      import {cycle} from './cycle/a.js';
      export const shared=7;
      globalThis.mainRuns=(globalThis.mainRuns||0)+1;
      inc();globalThis.graphResult=[value,same,cycle()];
      globalThis.loadChunk=()=>import('./lazy.js').then(ns=>{globalThis.lazyValue=ns.default});
    )JS", "https://modules.test/graph/main.js");
    assert(main && page.runtime.module_state(main) == BrowserScriptModuleState::Loading);
    assert(!page.runtime.module_evaluation_started(main));
    auto requests = page.runtime.take_module_requests();
    assert(requests.size() == 2);
    for (const auto &request : requests)
    {
        assert(request.referrer == "https://modules.test/graph/main.js");
        if (request.url == "https://modules.test/graph/counter.js")
            page.provide(request, "globalThis.counterRuns=(globalThis.counterRuns||0)+1;export let value=1;export function inc(){value++}");
        else
        {
            assert(request.url == "https://modules.test/graph/cycle/a.js");
            page.provide(request, "import {b} from './b.js';export function a(){return 'a'}export function cycle(){return b()}");
        }
    }
    evaluate(page.runtime, "if(globalThis.counterRuns||globalThis.mainRuns)throw Error('dependencies executed before graph fetch finished')");
    requests = page.runtime.take_module_requests();
    assert(requests.size() == 1 && requests[0].url == "https://modules.test/graph/cycle/b.js");
    page.provide(requests[0], "import {a} from './a.js';export function b(){return a()+'b'}");
    page.tick();
    assert(page.runtime.module_state(main) == BrowserScriptModuleState::Fulfilled);
    assert(page.runtime.module_evaluation_started(main));
    evaluate(page.runtime, "if(counterRuns!==1||mainRuns!==1||JSON.stringify(graphResult)!=='[2,2,\"ab\"]')throw Error('cycle/live binding/once')");
    evaluate(page.runtime, "loadChunk();loadChunk()");
    requests = page.runtime.take_module_requests();
    assert(requests.size() == 1 && requests[0].url == "https://modules.test/graph/lazy.js");
    page.provide(requests[0], "import {shared} from './main.js';globalThis.lazyRuns=(globalThis.lazyRuns||0)+1;export default shared+1");
    page.tick();
    evaluate(page.runtime, "if(lazyValue!==8||lazyRuns!==1||mainRuns!==1)throw Error('dynamic namespace/back import singleton')");
    assert(page.runtime.take_module_requests().empty());
    // Replacing global Promise does not replace the engine's import() capability.
    evaluate(page.runtime, "globalThis.savedPromise=Promise;globalThis.Promise=function(){throw Error('polyfill must not construct dynamic import promise')};loadChunk()");
    page.tick();
    evaluate(page.runtime, "Promise=savedPromise;if(lazyValue!==8||lazyRuns!==1)throw Error('intrinsic import promise')");
}

static void metadata_redirect_and_inline()
{
    ModulePage page;
    auto entry = page.runtime.start_module("import {x} from './dep.js';globalThis.meta=[import.meta.url,x]",
        "https://modules.test/redirect.js", "https://modules.test/final/main.js");
    auto requests = page.runtime.take_module_requests();
    assert(requests.size() == 1 && requests[0].url == "https://modules.test/final/dep.js");
    assert(requests[0].referrer == "https://modules.test/final/main.js");
    page.provide(requests[0], "export const x=import.meta.url", "https://modules.test/cdn/dependency.js");
    page.tick();
    assert(page.runtime.module_state(entry) == BrowserScriptModuleState::Fulfilled);
    evaluate(page.runtime, "if(meta[0]!=='https://modules.test/final/main.js'||meta[1]!=='https://modules.test/cdn/dependency.js')throw Error('final import.meta.url')");
    entry = page.runtime.start_module("globalThis.inlineRuns=(globalThis.inlineRuns||0)+1;globalThis.inlineMeta=import.meta.url",
        "https://modules.test/document.html", "https://modules.test/base/", true);
    const auto second = page.runtime.start_module("globalThis.inlineRuns++;", "https://modules.test/document.html",
        "https://modules.test/base/", true);
    assert(entry != second);
    page.tick();
    evaluate(page.runtime, "if(inlineRuns!==2||inlineMeta!=='https://modules.test/base/')throw Error('inline module identity/base')");
}

static void preload_and_link_errors()
{
    ModulePage page;
    const auto preload = page.runtime.preload_module("import {n} from './number.js';globalThis.preloadRan=n;export const x=n+1",
        "https://modules.test/preload.js");
    auto requests = page.runtime.take_module_requests();
    assert(requests.size() == 1);
    page.provide(requests[0], "globalThis.numberRan=1;export const n=41");
    page.tick();
    assert(page.runtime.module_state(preload) == BrowserScriptModuleState::Fulfilled);
    assert(!page.runtime.module_evaluation_started(preload));
    evaluate(page.runtime, "if(globalThis.preloadRan||globalThis.numberRan)throw Error('preload executed module')");
    const auto entry = page.runtime.start_module("throw Error('must use cached preload source')", "https://modules.test/preload.js");
    page.tick();
    assert(page.runtime.module_state(entry) == BrowserScriptModuleState::Fulfilled);
    evaluate(page.runtime, "if(preloadRan!==41||numberRan!==1)throw Error('preload promotion')");
    const auto unrelated = page.runtime.start_module("import './later.js';globalThis.unrelatedMeta=import.meta.url", "https://modules.test/unrelated.js");
    const auto independent_requests = page.runtime.take_module_requests();
    assert(independent_requests.size() == 1);
    const auto bad = page.runtime.preload_module("import {absent} from './number.js';globalThis.invalidLinkRan=1",
        "https://modules.test/missing-export.js");
    assert(page.runtime.module_state(bad) == BrowserScriptModuleState::Rejected);
    assert(!page.runtime.module_evaluation_started(bad));
    evaluate(page.runtime, "if(globalThis.invalidLinkRan)throw Error('invalid link executed');import('./number.js').then(ns=>globalThis.stillShared=ns.n)");
    page.provide(independent_requests[0], "export const later=1");
    page.tick();
    assert(page.runtime.module_state(unrelated) == BrowserScriptModuleState::Fulfilled);
    evaluate(page.runtime, "if(stillShared!==41||unrelatedMeta!=='https://modules.test/unrelated.js')throw Error('link failure isolated from shared and pending modules')");
}

static void top_level_await_and_rejections()
{
    ModulePage page;
    const auto wait = page.runtime.start_module("await new Promise(r=>document.addEventListener('DOMContentLoaded',r,{once:true}));globalThis.tlaDone=true",
        "https://modules.test/wait.js");
    assert(page.runtime.module_state(wait) == BrowserScriptModuleState::Evaluating);
    assert(page.runtime.module_evaluation_started(wait));
    page.runtime.lifecycle("DOMContentLoaded");
    page.tick();
    assert(page.runtime.module_state(wait) == BrowserScriptModuleState::Fulfilled);
    evaluate(page.runtime, "if(!tlaDone)throw Error('TLA waits for lifecycle without deadlock')");
    const auto parent = page.runtime.start_module("import './reject.js';globalThis.tlaParentRan=1", "https://modules.test/parent.js");
    auto requests = page.runtime.take_module_requests();
    assert(requests.size() == 1);
    page.provide(requests[0], "await Promise.resolve();throw new RangeError('tla child rejection')");
    page.tick();
    assert(page.runtime.module_state(parent) == BrowserScriptModuleState::Rejected);
    assert(page.runtime.module_evaluation_started(parent));
    evaluate(page.runtime, "if(globalThis.tlaParentRan)throw Error('TLA rejected dependency ran parent');import('./parent.js').catch(e=>globalThis.tlaErrorType=e instanceof RangeError)");
    page.tick();
    evaluate(page.runtime, "if(!tlaErrorType)throw Error('dynamic rejected TLA reason identity')");
    evaluate(page.runtime, "import('./syntax.js').catch(e=>globalThis.syntaxType=e instanceof SyntaxError);import('./missing.js').catch(e=>globalThis.missingType=e instanceof TypeError)");
    requests = page.runtime.take_module_requests();
    assert(requests.size() == 2);
    for (const auto &request : requests)
    {
        if (request.url == "https://modules.test/syntax.js") page.provide(request, "export const = 1");
        else
        {
            BrowserScriptResponse response;
            response.status = 404; response.error = "fixture missing module";
            page.runtime.provide_module(request.token, response);
        }
    }
    page.tick();
    evaluate(page.runtime, "if(!syntaxType||!missingType)throw Error('module fetch/syntax rejection types')");
    const auto before = page.logs.size();
    evaluate(page.runtime, "Promise.reject(Error('caught rejection')).catch(()=>{})");
    page.tick();
    assert(page.logs.size() == before);
    evaluate(page.runtime, "(async()=>{await 0;throw Error('detached async diagnostic')})()");
    page.tick();
    assert(page.logs.size() == before + 1 && page.logs.back().find("detached async diagnostic") != std::string::npos);
    const auto invalid = page.runtime.start_module("import './unused.js' with {type:'json'}", "https://modules.test/attributes.js");
    assert(page.runtime.module_state(invalid) == BrowserScriptModuleState::Rejected);
    assert(page.runtime.take_module_requests().empty());
}

static void work_limits_and_navigation()
{
    ModulePage page;
    const auto infinite = page.runtime.start_module("while(true){} export const never=1", "https://modules.test/infinite.js");
    assert(page.runtime.module_state(infinite) == BrowserScriptModuleState::Rejected);
    assert(page.runtime.module_evaluation_started(infinite));
    evaluate(page.runtime, "document.body.textContent='VM still usable';globalThis.afterInterrupt=1");
    const auto oom = page.runtime.start_module("await 0;new ArrayBuffer(80*1024*1024)", "https://modules.test/tla-oom.js");
    page.tick();
    assert(page.runtime.module_state(oom) == BrowserScriptModuleState::Rejected);
    assert(page.runtime.module_evaluation_started(oom) && page.runtime.allocation_failures() > 0);
    evaluate(page.runtime, "document.body.appendChild(document.createElement('span'));globalThis.afterModuleOOM=1");

    const auto waiting = page.runtime.start_module("import './pending.js'", "https://modules.test/pending-root.js");
    auto stale = page.runtime.take_module_requests();
    assert(stale.size() == 1 && page.runtime.module_state(waiting) == BrowserScriptModuleState::Loading);
    page.attach();
    assert(page.runtime.module_state(waiting) == BrowserScriptModuleState::Unknown);
    const auto next = page.runtime.start_module("import './pending.js';globalThis.currentPageModule=true", "https://modules.test/new-root.js");
    auto current = page.runtime.take_module_requests();
    assert(current.size() == 1 && current[0].token != stale[0].token);
    page.provide(stale[0], "throw Error('stale navigation response executed')");
    assert(page.runtime.module_state(next) == BrowserScriptModuleState::Loading);
    page.provide(current[0], "export const n=1");
    page.tick();
    evaluate(page.runtime, "if(!currentPageModule)throw Error('new navigation graph')");
    const auto oversized = page.runtime.start_module(std::string(4 * 1024 * 1024 + 1, ' '), "https://modules.test/oversized.js");
    assert(page.runtime.module_state(oversized) == BrowserScriptModuleState::Rejected);
    assert(!page.runtime.module_evaluation_started(oversized));
    std::string many;
    for (unsigned i = 0; i < 260; ++i) many += "import './limit-" + std::to_string(i) + ".js';";
    const auto limited = page.runtime.start_module(many, "https://modules.test/too-many.js");
    assert(page.runtime.module_state(limited) == BrowserScriptModuleState::Rejected);
    assert(page.runtime.take_module_requests().size() <= 255);
    evaluate(page.runtime, "document.body.setAttribute('data-recovered','yes')");
    // Pending native dynamic imports/TLA roots are released on repeated teardown.
    for (unsigned i = 0; i < 4; ++i)
    {
        page.attach();
        evaluate(page.runtime, "import('./abandoned.js');");
        page.runtime.start_module("await new Promise(()=>{});", "https://modules.test/abandoned-tla.js");
    }
}

int main()
{
    graph_cycles_and_singleton();
    metadata_redirect_and_inline();
    preload_and_link_errors();
    top_level_await_and_rejections();
    work_limits_and_navigation();
    std::puts("ES modules: asynchronous graph, cycles/live bindings, singleton cache, dynamic import, preload, metadata, TLA, errors and navigation PASS");
}
