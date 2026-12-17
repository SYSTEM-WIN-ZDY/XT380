#include "browser_js.h"
#include "browser_parser_memory.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <algorithm>
#include <fstream>
#include <sstream>

class InteractionContainer final : public litehtml::document_container
{
public:
    bool throw_on_element = false;
    std::map<std::string, std::string> imported_css;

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
    void import_css(litehtml::string &text, const litehtml::string &url, litehtml::string &base) override
    {
        const auto found = imported_css.find(url);
        text = found == imported_css.end() ? "" : found->second;
        if (found != imported_css.end()) base = url;
    }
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

static litehtml::document::ptr parse(const std::string &html, InteractionContainer &container)
{
    BrowserParserScope scope;
    auto document = litehtml::document::createFromString(html, &container, litehtml::master_css);
    assert(document && document->root());
    document->render(600);
    return document;
}

static void evaluate(BrowserScriptRuntime &runtime, const std::string &source)
{
    if (!runtime.evaluate(source, "dom-interaction-test.js"))
    {
        std::fprintf(stderr,"%s\n",runtime.last_error().c_str());
        std::abort();
    }
}

struct Entry {std::string url, state;};

static void dom_and_history(InteractionContainer &container)
{
    auto document = parse("<!doctype html><html><head></head><body><svg id='original' viewBox='0 0 10 10'>"
        "<path id='vector' d='M0 0h10v10z'></path><foreignObject><div id='foreign'>html</div></foreignObject></svg>"
        "<template id='server-template'><b id='inert'>content</b></template></body></html>",container);
    BrowserScriptRuntime runtime;
    std::vector<Entry> entries {{"https://dom.test/base/page", "null"}};
    std::size_t index = 0;
    int queued_go = 0;
    bool go_pending = false;
    std::vector<std::string> logs;
    unsigned scripts_added = 0, links_added = 0;
    BrowserScriptViewport viewport;
    viewport.width=600;viewport.height=400;viewport.outer_width=614;viewport.outer_height=470;
    viewport.scroll_width=1000;viewport.scroll_height=2000;
    BrowserScriptHost host;
    host.log = [&](const std::string &message){logs.push_back(message);};
    host.script_added = [&](const litehtml::element::ptr &node){if (node->parent()) ++scripts_added;};
    host.link_added = [&](const litehtml::element::ptr &node){if (node->parent()) ++links_added;};
    host.current_url = [&]{return entries[index].url;};
    host.history_state = [&]{return entries[index].state;};
    host.history_length = [&]{return static_cast<unsigned>(entries.size());};
    host.history_update = [&](const std::string &url,bool replace,const std::string &state){
        if(state.size()>256*1024)return false;
        if(replace)entries[index]={url,state};
        else{entries.resize(index+1);entries.push_back({url,state});++index;}
        return true;
    };
    host.history_go = [&](int delta){queued_go=delta;go_pending=true;};
    host.viewport = [&]{return viewport;};
    host.scroll_to = [&](double x,double y){
        viewport.scroll_x=std::clamp(x,0.0,viewport.scroll_width-viewport.width);
        viewport.scroll_y=std::clamp(y,0.0,viewport.scroll_height-viewport.height);
    };
    runtime.attach(document,entries.front().url,host);
    if (!runtime.active())
    {
        std::fprintf(stderr,"Bootstrap: %s\n",runtime.last_error().c_str());
        std::abort();
    }
    evaluate(runtime,R"JS(
      function check(value,message){if(!value)throw Error(message)}
      const svg=document.getElementById('original'),path=document.getElementById('vector');
      check(svg instanceof SVGElement&&path instanceof SVGElement&&!(svg instanceof HTMLElement),'actual SVG constructor identity');
      check(path.namespaceURI==='http://www.w3.org/2000/svg'&&path.localName==='path'&&path.nodeName==='path','SVG names');
      check(document.getElementById('foreign').namespaceURI==='http://www.w3.org/1999/xhtml','foreignObject HTML integration point');
      const server=document.getElementById('server-template');
      check(server instanceof HTMLTemplateElement&&server.childNodes.length===0&&document.getElementById('inert')===null,'parsed template is inert');
      check(server.content instanceof DocumentFragment&&!(server.content instanceof Element)&&server.content.firstChild.id==='inert','template fragment identity');
      const template=document.createElement('template');template.innerHTML='<section><span id="static">hello</span><svg viewBox="0 0 1 1"><path d="M0 0h1v1z"></path></svg><template><i>nested</i></template></section>';
      check(template.childNodes.length===0&&template.content.firstChild.tagName==='SECTION','template parsing target');
      const copied=template.cloneNode(true);
      check(copied.content!==template.content&&copied.content.firstChild!==template.content.firstChild,'template clone has independent fragment');
      check(copied.content.querySelector('path') instanceof SVGElement,'clone preserves parsed SVG namespace');
      check(copied.content.querySelector('template').content.firstChild.textContent==='nested','clone preserves nested template content');
      document.body.appendChild(copied.content);
      check(copied.content.childNodes.length===0&&document.getElementById('static').textContent==='hello','fragment insertion transfers real nodes');
      const detached=document.createElementNS('http://www.w3.org/2000/svg','linearGradient');
      check(detached.localName==='linearGradient'&&detached.cloneNode().namespaceURI===detached.namespaceURI,'detached namespaced clone');
      detached.setAttributeNS('http://www.w3.org/1999/xlink','xlink:href','#paint');
      check(detached.getAttributeNS('http://www.w3.org/1999/xlink','href')==='#paint','namespaced attribute lookup');
      detached.removeAttributeNS('http://www.w3.org/1999/xlink','href');
      check(detached.getAttribute('xlink:href')===null,'namespaced attribute removal');
      const parent=document.createElement('div'),a=document.createElement('i'),c=document.createElement('b');
      parent.appendChild(a);parent.appendChild(c);parent.insertBefore(c,a);check(parent.firstChild===c,'existing child can move within parent');
      parent.appendChild(c);check(parent.lastChild===c,'existing child can append within parent');
      let cycle=false;try{a.appendChild(parent)}catch(error){cycle=error.name==='HierarchyRequestError'}check(cycle,'true insertion cycle rejected');
      let missing=false;try{parent.insertBefore(document.createElement('u'),document.body)}catch(error){missing=error.name==='NotFoundError'}check(missing,'invalid insertion reference rejected');
      const link=document.createElement('link');link.rel='stylesheet';link.crossOrigin='anonymous';link.referrerPolicy='no-referrer';link.relList.add('preload');
      check(link.relList.contains('stylesheet')&&link.relList.contains('preload')&&link.getAttribute('crossorigin')==='anonymous'&&link.getAttribute('referrerpolicy')==='no-referrer','link properties map to real attributes');
      check(link.getAttributeNames().includes('crossorigin')&&link.getAttributeNames().includes('referrerpolicy'),'native attribute name enumeration');
      check(link.relList.supports('not-a-link-kind')===false,'unsupported rel remains unsupported');
      const inertTemplate=document.createElement('template');document.body.appendChild(inertTemplate);
      inertTemplate.innerHTML='<script src="/inert.js"></script><link rel="stylesheet" href="/inert.css">';
      check(innerWidth===600&&innerHeight===400&&outerWidth===614&&scrollX===0,'native viewport getters');
      let resized=0,scrolled=0;addEventListener('resize',()=>resized++);addEventListener('scroll',()=>scrolled++);
      scrollTo({left:15,top:150});check(scrollX===15&&scrollY===150&&pageYOffset===150,'native scroll bridge updates offsets');
      scrollBy(10,25);check(scrollX===25&&scrollY===175,'relative scroll bridge');
      globalThis.original={nested:{n:1},missing:undefined,number:NaN,big:123n,date:new Date(1700000000000),map:new Map(),set:new Set(),bytes:new Uint8Array([1,2,3])};
      original.self=original;original.map.set(original,'owner');original.set.add(original);
      history.replaceState({initial:true},'',location.href);
      history.pushState(original,'','/route#first');original.nested.n=9;original.bytes[0]=99;
      check(location.pathname==='/route'&&location.hash==='#first'&&history.length===2,'same-document URL and native history length');
      const saved=history.state;check(saved!==original&&saved.nested.n===1&&saved.self===saved&&saved.missing===undefined&&Number.isNaN(saved.number)&&saved.big===123n,'history structured clone and cycles');
      check(saved.date.getTime()===1700000000000&&saved.map.get(saved)==='owner'&&saved.set.has(saved)&&saved.bytes[0]===1,'history date/map/set/typed array clone');
      let security=false;try{history.pushState({},'','https://other.test/')}catch(error){security=error.name==='SecurityError'}check(security&&history.length===2,'cross-origin history URL rejected');
      let cloneError=false;try{history.pushState({callback(){}},'','/bad')}catch(error){cloneError=error.name==='DataCloneError'}check(cloneError&&history.length===2,'uncloneable history data rejected');
      let quota=false;try{history.pushState('x'.repeat(300000),'','/oversized')}catch(error){quota=error.name==='DataCloneError'}check(quota&&history.length===2,'oversized history payload rejected before serialization');
      globalThis.events=[];addEventListener('popstate',event=>events.push([event.state,location.href,event.isTrusted]));
      history.pushState({second:true},'','/route#second');history.back();check(events.length===0,'history traversal waits for host task');
    )JS");
    assert(scripts_added==0&&links_added==0);
    evaluate(runtime,"const liveScript=document.createElement('script');liveScript.src='/live.js';document.body.appendChild(liveScript);const liveLink=document.createElement('link');liveLink.rel='stylesheet';liveLink.href='/live.css';document.head.appendChild(liveLink)");
    assert(scripts_added==1&&links_added==1);
    assert(go_pending&&queued_go==-1&&index==2);
    --index;go_pending=false;runtime.history_changed(entries[index].url,entries[index].state);
    runtime.view_changed("resize");runtime.view_changed("scroll");
    evaluate(runtime,R"JS(
      check(events.length===1&&events[0][0].nested.n===1&&events[0][2]===true,'native popstate restores cloned state');
      check(resized===1&&scrolled===1,'native view events reach listeners');
      events[0][0].nested.n=77;history.forward();
    )JS");
    assert(go_pending&&queued_go==1);
    ++index;go_pending=false;runtime.history_changed(entries[index].url,entries[index].state);
    evaluate(runtime,"history.back()");
    assert(go_pending&&queued_go==-1);
    --index;go_pending=false;runtime.history_changed(entries[index].url,entries[index].state);
    evaluate(runtime,"check(events.length===3&&events[2][0].nested.n===1&&events[0][0]!==events[2][0],'popstate restores independent snapshots on each traversal')");
    if(!logs.empty()){for(const auto &log:logs)std::fprintf(stderr,"%s\n",log.c_str());std::abort();}
    assert(runtime.allocation_failures()==0);
}

static void dom_brands_and_focus(InteractionContainer &container)
{
    auto document = parse("<!doctype html><html><body><button id='first'>First</button>"
                          "<button id='second'>Second</button></body></html>", container);
    BrowserScriptRuntime runtime;
    litehtml::element::ptr native_focus;
    unsigned focus_calls = 0;
    BrowserScriptHost host;
    host.focus = [&](const litehtml::element::ptr &element)
    {
        native_focus = element;
        ++focus_calls;
    };
    runtime.attach(document, "https://dom.test/focus", host);
    assert(runtime.active());
    evaluate(runtime, R"JS(
      function check(value,message){if(!value)throw Error(message)}
      const brand=value=>Object.prototype.toString.call(value);
      for(const constructor of [Node,Element,HTMLElement,SVGElement,MathMLElement,DocumentFragment,
                                HTMLTemplateElement,HTMLLinkElement,HTMLAnchorElement,Document]){
        const descriptor=Object.getOwnPropertyDescriptor(constructor.prototype,Symbol.toStringTag);
        check(descriptor&&descriptor.value===constructor.name&&!descriptor.enumerable&&
              !descriptor.writable&&descriptor.configurable,'Web IDL prototype brand descriptor');
      }
      check(brand({})==='[object Object]'&&brand(document)==='[object Document]',
            'DOM interfaces are distinct from plain objects');
      check(brand(document.createDocumentFragment())==='[object DocumentFragment]'&&
            brand(document.createElement('template'))==='[object HTMLTemplateElement]'&&
            brand(document.createElement('a'))==='[object HTMLAnchorElement]'&&
            brand(document.createElement('link'))==='[object HTMLLinkElement]','HTML interface brands');
      check(brand(document.createElementNS('http://www.w3.org/2000/svg','svg'))==='[object SVGElement]'&&
            brand(document.createElementNS('http://www.w3.org/1998/Math/MathML','math'))==='[object MathMLElement]'&&
            brand(document.createElementNS(null,'custom'))==='[object Element]','namespace interface brands');
      globalThis.first=document.getElementById('first');
      globalThis.second=document.getElementById('second');
      globalThis.proxy=new Proxy(first,{});
      globalThis.focusEvents=[];
      first.addEventListener('focus',function(event){focusEvents.push([this,event.target,event.isTrusted])});
      check(proxy!==first&&brand(proxy)==='[object HTMLElement]','transparent proxy preserves DOM brand');
      proxy.focus();
      check(document.activeElement===first&&document.activeElement!==proxy,
            'focus records the canonical DOM wrapper');
      check(focusEvents.length===1&&focusEvents[0][0]===first&&focusEvents[0][1]===first,
            'focus listener receiver and event target use canonical identity');
      proxy.focus();
      check(focusEvents.length===1,'focusing the active node does not duplicate focus events');
      second.focus();
      check(document.activeElement===second,'another element can receive focus');
      first.addEventListener('keydown',event=>{if(event.key==='Escape')proxy.focus()});
    )JS");
    const auto first = document->root()->select_one("#first");
    const auto second = document->root()->select_one("#second");
    assert(focus_calls == 3 && native_focus == second);
    runtime.dispatch(first, "focus");
    runtime.dispatch(first, "keydown", "Escape", 27);
    assert(focus_calls == 4 && native_focus == first);
    runtime.collect_garbage();
    evaluate(runtime, R"JS(
      check(document.activeElement===first&&first===document.getElementById('first'),
            'native focus then proxy focus on Escape preserves query identity after GC');
      check(focusEvents.length===2&&focusEvents[1][0]===first&&focusEvents[1][1]===first&&
            focusEvents[1][2]===true,'native focus dispatch remains canonical and trusted');
    )JS");
    assert(runtime.allocation_failures() == 0);
}

int main()
{
    InteractionContainer container;
    dom_and_history(container);
    dom_brands_and_focus(container);
    std::puts("DOM interactions: template/fragment, namespaces, clone/move, links, native history/state, viewport, "
              "interface brands and focus identity PASS");
    return 0;
}
