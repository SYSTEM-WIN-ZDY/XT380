#include "browser_js.h"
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

static void evaluate(BrowserScriptRuntime &runtime, const char *source)
{
    if (!runtime.evaluate(source, "host-test.js"))
    {
        std::fprintf(stderr, "%s\n", runtime.last_error().c_str());
        std::abort();
    }
}

static void test_node_lifetime(FormsContainer &container)
{
    auto document = parse("<!doctype html><html><head></head><body></body></html>", container);
    BrowserScriptRuntime runtime;
    BrowserScriptHost host;
    std::vector<litehtml::element::ptr> pending_scripts;
    host.script_added = [&](const litehtml::element::ptr &node) {
        if (!*node->get_attr("src", "")) return;
        runtime.retain_node(node);
        pending_scripts.push_back(node);
    };
    runtime.attach(document, "https://gc.test/", host);
    assert(runtime.active());
    evaluate(runtime, R"JS(
      function check(ok,message){if(!ok)throw Error(message)}
      globalThis.attachedEvents=0;
      (()=>{const parent=document.createElement('div');parent.id='connected';
      const child=document.createElement('button');child.id='connected-child';child.marker=23;child.self=child;
      child.addEventListener('verify',()=>attachedEvents++);parent.appendChild(child);document.body.appendChild(parent)})();
    )JS");
    runtime.collect_garbage();
    evaluate(runtime, R"JS(
      (()=>{const child=document.getElementById('connected-child');check(child.marker===23&&child.self===child,'connected wrapper identity and expando survive GC');child.dispatchEvent(new Event('verify'));check(attachedEvents===1,'connected listener survives GC');
      check(child.querySelectorAll('button').length===0&&document.getElementById('connected').querySelector('*')===child,'Element queries exclude context itself');
      check(document.querySelector('html')===document.documentElement,'Document query includes html root')})();
    )JS");
    runtime.collect_garbage();
    const auto connected_baseline = runtime.live_nodes();
    evaluate(runtime, R"JS(
      globalThis.detachedEvents=0;
      (()=>{const parent=document.createElement('section');parent.marker=41;parent.self=parent;
      const sibling=document.createElement('i');sibling.marker=42;sibling.self=sibling;
      sibling.addEventListener('verify',()=>detachedEvents++);parent.appendChild(sibling);
      const child=document.createElement('b');parent.appendChild(child);globalThis.keepChild=child})();
    )JS");
    runtime.collect_garbage();
    evaluate(runtime, R"JS(
      (()=>{const parent=keepChild.parentNode,sibling=parent.firstChild;
      check(parent.marker===41&&parent.self===parent&&sibling.marker===42&&sibling.self===sibling,'child retains detached ancestors, sibling state and identity');
      sibling.dispatchEvent(new Event('verify'));check(detachedEvents===1,'detached sibling listener survives GC');
      const destination=document.createElement('article');destination.marker=44;destination.self=destination;destination.appendChild(keepChild);
      check(keepChild.parentNode===destination&&parent.children.length===1,'moving subtree updates parent and old children')})();
    )JS");
    runtime.collect_garbage();
    evaluate(runtime, "check(keepChild.parentNode.marker===44&&keepChild.parentNode.self===keepChild.parentNode,'moved child retains new ancestor identity');keepChild=null;");
    runtime.collect_garbage();
    assert(runtime.live_nodes() == connected_baseline);

    evaluate(runtime, R"JS(
      globalThis.removedEvents=0;
      (()=>{const host=document.createElement('div');host.id='replace-host';host.innerHTML='<section><span>old subtree</span><b>sibling</b></section>';
      document.body.appendChild(host);globalThis.oldTree=host.firstChild;oldTree.marker=71;oldTree.lastChild.marker=72;
      oldTree.lastChild.addEventListener('verify',()=>removedEvents++);host.innerHTML='<p>replacement</p>';
      check(oldTree.parentNode===null&&oldTree.children.length===2,'innerHTML detaches without clearing retained subtree');
      globalThis.oldTextTree=host.firstChild;oldTextTree.marker=73;host.textContent='new text'})();
    )JS");
    runtime.collect_garbage();
    evaluate(runtime, R"JS(
      check(oldTree.marker===71&&oldTree.lastChild.marker===72&&oldTree.firstChild.parentNode===oldTree,'retained old subtree remains intact after GC');
      oldTree.lastChild.dispatchEvent(new Event('verify'));check(removedEvents===1,'removed subtree listener remains');
      check(oldTextTree.parentNode===null&&oldTextTree.marker===73&&oldTextTree.textContent==='replacement','textContent preserves removed subtree');
      oldTree=null;oldTextTree=null;
      globalThis.pendingLoaded=false;
      (()=>{const script=document.createElement('script');script.src='/pending.js';script.marker=81;script.onload=function(){pendingLoaded=this.marker===81};document.head.appendChild(script);script.remove()})();
    )JS");
    runtime.collect_garbage();
    assert(pending_scripts.size() == 1);
    runtime.dispatch(pending_scripts.front(), "load");
    evaluate(runtime, "check(pendingLoaded,'explicit pending script pin retains detached onload/expando');");
    runtime.release_node(pending_scripts.front());
    pending_scripts.clear();
    runtime.collect_garbage();
    const auto baseline = runtime.live_nodes();

    // Detached parent/child bidirectional native edges form real JS GC cycles.
    // Lifetime allocation may exceed 50k, but simultaneously live nodes remain bounded.
    for (unsigned batch = 0; batch < 12; ++batch)
        evaluate(runtime, R"JS(
          for(let i=0;i<5000;i++){const parent=document.createElement('div'),child=document.createElement('span');
          parent.appendChild(child);child.listener=()=>parent;child.addEventListener('verify',child.listener);
          const clone=parent.cloneNode(true);clone.marker=i}
        )JS");
    runtime.collect_garbage();
    assert(runtime.live_nodes() == baseline);

    evaluate(runtime, R"JS(
      globalThis.heldNodes=[];globalThis.cloneSource=document.createElement('div');
      cloneSource.innerHTML='<i></i>'.repeat(128);let quotaError='';
      try{for(let i=0;i<51000;i++)heldNodes.push(document.createElement('em'))}catch(error){quotaError=error.name}
      check(quotaError==='RangeError'&&heldNodes.length>45000,'live node ceiling remains enforced');
      heldNodes.pop();let cloneError='';try{cloneSource.cloneNode(true)}catch(error){cloneError=error.name}
      check(cloneError==='RangeError','failed deep clone reports RangeError instead of returning null');
      heldNodes.push(document.createElement('em')); // Failed partial clone returned its native quota.
      heldNodes.pop();const oldLength=cloneSource.children.length;let fragmentError='';
      try{cloneSource.innerHTML='<b></b><i></i>'}catch(error){fragmentError=error.name}
      check(fragmentError==='RangeError'&&cloneSource.children.length===oldLength,'fragment counts unwrapped nodes and fails atomically');
      heldNodes=null;cloneSource=null;
    )JS");
    runtime.collect_garbage();
    assert(runtime.live_nodes() == baseline);

    evaluate(runtime, R"JS(
      globalThis.fair=[];setTimeout(()=>{const deadline=performance.now()+10;while(performance.now()<deadline){}fair.push('first')},0);
      setTimeout(()=>fair.push('second'),0);
    )JS");
    runtime.pump(1000);
    evaluate(runtime, "check(fair.join(',')==='first','long timer callback returns to native loop before next due callback');");
    runtime.pump(1011);
    evaluate(runtime, "check(fair.join(',')==='first,second','next event-loop turn runs remaining due callback');");
}

static void test_raw_text_and_out_of_memory(FormsContainer &container)
{
    std::string template_html;
    for (unsigned i = 0; i < 3000; ++i) template_html += "<div class='template'>literal 中文</div> ";
    auto document = parse("<html><head><title>literal &lt;b&gt;title&lt;/b&gt;</title></head><body>"
                          "<textarea id='template'>" + template_html +
                          "</textarea><textarea id='spaces'> \n  \t</textarea></body></html>", container);
    const auto textarea = document->root()->select_one("#template");
    const auto title = document->root()->select_one("title");
    assert(textarea && textarea->children().size() == 1 && textarea->children().front()->is_text());
    assert(title && title->children().size() == 1 && title->children().front()->is_text());
    std::string actual;
    textarea->get_text(actual);
    assert(actual == template_html);
    assert(textarea->select_all("div").empty());
    const auto spaces = document->root()->select_one("#spaces");
    assert(spaces && spaces->children().size() == 1 && spaces->children().front()->is_text());
    std::string whitespace;
    spaces->get_text(whitespace);
    assert(whitespace == " \n  \t");

    BrowserScriptRuntime runtime;
    runtime.attach(document, "https://memory.test/", {});
    evaluate(runtime, "if(document.getElementById('template').childNodes.length!==1||"
                      "document.getElementById('template').querySelector('div')!==null||"
                      "document.querySelector('title').textContent!=='literal <b>title</b>')"
                      "throw Error('RCDATA must be one literal Text node');");
    evaluate(runtime, R"JS(
      (()=>{
      for(const tag of ['script','style']){
        const element=document.createElement(tag),source='if(a < b){value="<b>&amp;</b>";}\n'+ '<'.repeat(60000);
        element.innerHTML=source;
        if(element.childNodes.length!==1||element.textContent!==source||element.innerHTML!==source)throw Error('raw innerHTML changed source');
        const retained=element.firstChild;element.innerHTML='';
        if(element.firstChild!==null||retained.parentNode!==null||retained.data!==source)throw Error('raw replacement destroyed old Text node');
      }
      for(const tag of ['textarea','title']){
        const element=document.createElement(tag);element.innerHTML='<b>literal</b>&amp;&#x4e2d;';
        if(element.childNodes.length!==1||element.textContent!=='<b>literal</b>&中'||element.querySelector('b')!==null)throw Error('RCDATA fragment context');
        element.innerHTML=' \n \t';if(element.childNodes.length!==1||element.textContent!==' \n \t')throw Error('whitespace RCDATA fragment');
        element.innerHTML='<'.repeat(60000);if(element.childNodes.length!==1||element.textContent!=='<'.repeat(60000))throw Error('RCDATA characters are not markup nodes');
      }
      })();
    )JS");
    container.throw_on_element = true;
    evaluate(runtime, "let nativeFailureCaught=false;try{document.createElement('div')}catch(error){"
                      "nativeFailureCaught=/injected conversion failure/.test(String(error))}"
                      "if(!nativeFailureCaught)throw Error('native exception escaped the JavaScript boundary');");
    container.throw_on_element = false;
    evaluate(runtime, "document.createElement('span').textContent='native exception recovered';");
    runtime.collect_garbage();
    const auto baseline_memory = runtime.memory_bytes();
    const auto baseline_large = runtime.memory_statistics().large_live_bytes;
    evaluate(runtime, "globalThis.memoryBuffer=new Uint8Array(1024*1024);"
                      "globalThis.memoryString='a'.repeat(600000);globalThis.memoryArray=Array(10000).fill(1);");
    const auto allocation_stats = runtime.memory_statistics();
    const auto classes = runtime.memory_breakdown();
    assert(allocation_stats.large_live_bytes >= baseline_large + 1024 * 1024);
    assert(allocation_stats.large_peak_bytes >= allocation_stats.large_live_bytes);
    assert(allocation_stats.largest_successful_allocation >= 1024 * 1024);
    assert(classes.allocated == runtime.memory_bytes() && classes.accounted >= 1024 * 1024);
    // Upstream's scan omits rope strings and some internal object kinds. It is
    // a partial classification, while the allocator counts above are exact.
    assert(classes.objects > 0 && classes.strings > 0 && classes.fast_array_elements >= 10000);
    std::size_t bucket_bytes = 0, bucket_counts = 0;
    for (unsigned i = 0; i < 8; ++i)
    { bucket_bytes += allocation_stats.large_bucket_bytes[i]; bucket_counts += allocation_stats.large_bucket_counts[i]; }
    assert(bucket_bytes == allocation_stats.large_live_bytes && bucket_counts == allocation_stats.large_live_count);
    evaluate(runtime, "memoryBuffer=null;memoryString=null;memoryArray=null;");
    runtime.collect_garbage();
    assert(runtime.memory_statistics().large_live_bytes <= baseline_large);
    const char *pressure[] = {
        R"JS(globalThis.retained=[];
          try { for(let i=0;i<256;++i)retained.push(new Uint8Array(1024*1024)); }
          finally { retained=null; }
        )JS",
        R"JS(globalThis.retained=[];
          try { for(let i=0;i<50000;++i) {
            const parent=document.createElement('div');parent.self=parent;
            parent.addEventListener('test',()=>parent.cloneNode(true));retained.push(parent);
            for(let k=0;k<100;++k)parent['property'+k]={index:k,text:'x'.repeat(100)};
          }} finally { retained=null; }
        )JS"
    };
    for (const char *source : pressure)
    {
        const auto failures = runtime.allocation_failures();
        assert(!runtime.evaluate(source, "heap-pressure.js"));
        assert(runtime.allocation_failures() > failures);
        runtime.collect_garbage();
        assert(runtime.memory_bytes() < baseline_memory + 2 * 1024 * 1024);
        evaluate(runtime, R"JS(
          (()=>{const recovered=document.createElement('div');recovered.textContent='recovered';
          document.body.appendChild(recovered);
          if(recovered.parentNode!==document.body||recovered.cloneNode(true).textContent!=='recovered')
            throw Error('DOM did not recover after an allocation exception');
          recovered.remove();})();
        )JS");
        runtime.collect_garbage();
    }
}

static void test_dom_snapshots_and_native_events(FormsContainer &container)
{
    auto document = parse("<html><head><style>#rel::before{content:'before'}#rel::after{content:'after'}</style></head>"
                          "<body><div id='rel'><!--first--><b id='first'>one</b> <i id='last'>two</i><!--last--></div>"
                          "<div id='snapshots'></div></body></html>", container);
    BrowserScriptRuntime runtime;
    runtime.attach(document, "https://events.test/", {});
    evaluate(runtime, R"JS(
      function check(ok,message){if(!ok)throw Error(message)}
      (()=>{const p=document.getElementById('rel'),first=document.getElementById('first'),last=document.getElementById('last');
      check(document.firstChild===document.documentElement&&document.lastElementChild===document.documentElement,'Document relative getters retain the root');
      check(p.firstChild.nodeType===8&&p.lastChild.nodeType===8,'comments are real first and last children');
      check(p.firstElementChild===first&&p.lastElementChild===last,'element relatives exclude comments and CSS pseudo elements');
      check(first.nextSibling.nodeType===3&&first.nextElementSibling===last&&last.previousElementSibling===first,'direct sibling traversal preserves text nodes and element identity');
      check(!p.firstChild.previousSibling&&!p.lastChild.nextSibling,'relative endpoints are null');
      const firstList=p.childNodes,secondList=p.childNodes;
      check(firstList!==secondList&&firstList.item.call(secondList,0)===p.firstChild&&firstList.namedItem.call(secondList,'last')===last,'NodeList snapshot methods use their receiver');
      for(let i=0;i<64;i++)document.getElementById('snapshots').appendChild(document.createElement('span'));
      for(let i=0;i<100;i++)document.getElementById('snapshots').childNodes;
      })();
    )JS");
    const auto baseline = runtime.memory_bytes();
    evaluate(runtime, R"JS(
      (()=>{const parent=document.getElementById('snapshots');for(let i=0;i<4000;i++){
        const snapshot=parent.childNodes;if(snapshot.length!==64||snapshot.item(0)!==parent.firstChild)throw Error('unstable snapshot');
      }})();
    )JS");
    assert(runtime.memory_bytes() < baseline + 512 * 1024); // No explicit cycle collection for discarded snapshots.
    evaluate(runtime, R"JS(
      globalThis.scriptLoads=0;globalThis.windowLoads=0;globalThis.capturedLoads=0;
      globalThis.firstScript=document.createElement('script');globalThis.secondScript=document.createElement('script');
      firstScript.onload=()=>scriptLoads++;secondScript.onload=()=>scriptLoads++;
      document.head.appendChild(firstScript);document.head.appendChild(secondScript);
      window.addEventListener('load',()=>windowLoads++);
      document.addEventListener('load',event=>{if(event.target===firstScript||event.target===secondScript)capturedLoads++},true);
      globalThis.mouse=[];
      document.getElementById('first').addEventListener('mousedown',event=>mouse.push([event.type,event.button,event.buttons,event.which,event.isTrusted]));
      document.getElementById('first').addEventListener('mouseup',event=>mouse.push([event.type,event.button,event.buttons,event.which,event.isTrusted]));
      document.getElementById('first').addEventListener('click',event=>{event.preventDefault();mouse.push([event.type,event.button,event.buttons,event.which,event.isTrusted,event.detail])});
    )JS");
    runtime.dispatch(document->root()->select_one("script"), "load");
    const auto scripts = document->root()->select_all("script");
    assert(scripts.size() == 2);
    runtime.dispatch(scripts.back(), "load");
    evaluate(runtime, "check(scriptLoads===2&&windowLoads===0&&capturedLoads===2,'script load does not bubble to window but supports capture');");
    runtime.lifecycle("load");
    evaluate(runtime, "check(windowLoads===1,'window load is delivered by the document lifecycle once');");
    const auto first = document->root()->select_one("#first");
    runtime.dispatch(first, "mousedown");
    runtime.dispatch(first, "mouseup");
    assert(runtime.dispatch(first, "click"));
    evaluate(runtime, "check(JSON.stringify(mouse)===JSON.stringify([['mousedown',0,1,1,true],['mouseup',0,0,1,true],['click',0,0,1,true,1]]),'native left mouse event properties and cancellation');");
}

static void test_native_microtasks(FormsContainer &container)
{
    auto document = parse("<html><head></head><body><div id='observed'></div></body></html>", container);
    BrowserScriptRuntime runtime;
    BrowserScriptHost host;
    std::vector<std::string> messages;
    host.log = [&](const std::string &message) { messages.push_back(message); };
    runtime.attach(document, "https://microtasks.test/", host);
    evaluate(runtime, R"JS(
      globalThis.NativePromise=Promise;globalThis.originalThen=Promise.prototype.then;
      globalThis.microtaskTrace=[];globalThis.polyfillCalls=0;
      class QueueBasedPromise {
        static resolve(){if(++polyfillCalls>8)throw Error('recursive Promise-based microtask scheduler');
          return {then(callback){queueMicrotask(callback)}}}
      }
      globalThis.Promise=QueueBasedPromise;
      NativePromise.prototype.then=function(){throw Error('platform scheduler used a mutable Promise.prototype.then')};
      queueMicrotask(()=>microtaskTrace.push('first'));
      queueMicrotask(()=>{microtaskTrace.push('throw');throw Error('expected native microtask exception')});
      queueMicrotask(()=>microtaskTrace.push('last'));
      Promise.resolve().then(()=>microtaskTrace.push('polyfill'));
      globalThis.badObserver=new MutationObserver(()=>{microtaskTrace.push('observer-throw');throw Error('expected observer exception')});
      globalThis.goodObserver=new MutationObserver(records=>{if(records.length!==1)throw Error('lost observer record');microtaskTrace.push('observer-good')});
      badObserver.observe(document.getElementById('observed'),{attributes:true});
      goodObserver.observe(document.getElementById('observed'),{attributes:true});
      document.getElementById('observed').setAttribute('data-microtask','changed');
      if(microtaskTrace.length!==0)throw Error('microtasks ran synchronously');
      let rejected=false;try{queueMicrotask(3)}catch(error){rejected=error instanceof TypeError}
      if(!rejected)throw Error('non-callable microtask accepted');
    )JS");
    evaluate(runtime, R"JS(
      globalThis.Promise=NativePromise;NativePromise.prototype.then=originalThen;
      badObserver.disconnect();goodObserver.disconnect();
      if(polyfillCalls!==1||microtaskTrace.join(',')!=='first,throw,last,polyfill,observer-throw,observer-good')
        throw Error('native microtask FIFO or exception isolation failed: '+microtaskTrace.join(','));
      microtaskTrace=[];
      queueMicrotask(()=>{microtaskTrace.push('a');queueMicrotask(()=>microtaskTrace.push('c'))});
      NativePromise.resolve().then(()=>microtaskTrace.push('promise'));
      queueMicrotask(()=>microtaskTrace.push('b'));
    )JS");
    evaluate(runtime, "if(microtaskTrace.join(',')!=='a,promise,b,c')throw Error('Promise/native microtask queue order');");
    assert(std::count_if(messages.begin(), messages.end(), [](const std::string &line) {
        return line.find("expected native microtask exception") != std::string::npos;
    }) == 1);
    assert(std::count_if(messages.begin(), messages.end(), [](const std::string &line) {
        return line.find("expected observer exception") != std::string::npos;
    }) == 1);
    assert(runtime.allocation_failures() == 0 && runtime.memory_bytes() < 2 * 1024 * 1024);
}

static void test_form_names_and_anchor_urls(FormsContainer &container)
{
    auto document = parse("<html><head></head><body><form id='owner'><input id='token' name='f' value='1'>"
                          "<input name='_id'></form><form id='other'><input name='f' id='other-token'></form>"
                          "<input form='owner' name='external' id='outside'></body></html>", container);
    BrowserScriptRuntime runtime;
    runtime.attach(document, "https://named.test/base/page", {});
    evaluate(runtime, R"JS(
      (()=>{const form=document.getElementById('owner'),other=document.getElementById('other');
      if(typeof globalThis.__node!=='undefined')throw Error('private initializer exposed');
      if(form.f!==document.getElementById('token')||form.token!==form.f||form.f.value!=='1')throw Error('named form control identity/prototype');
      form.f.value='8';if(document.getElementById('token').value!=='8')throw Error('named form control value write');
      if(form.external!==document.getElementById('outside')||form.f===other.f||typeof form._id!=='number')throw Error('form ownership/internal identity');
      const control=document.createElement('input');control.name='late';form.appendChild(control);
      if(form.late!==control)throw Error('new named form control');control.name='renamed';
      if(form.late!==undefined||form.renamed!==control)throw Error('renamed form control');other.appendChild(control);
      if(form.renamed!==undefined||other.renamed!==control)throw Error('moved form control');
      const a=document.createElement('a');a.href='../doc?q=1#part';
      if(!(a instanceof HTMLAnchorElement)||!(a instanceof Element)||a.href!=='https://named.test/doc?q=1#part'||a.protocol!=='https:'||a.host!=='named.test'||a.hostname!=='named.test'||a.port!==''||a.pathname!=='/doc'||a.search!=='?q=1'||a.hash!=='#part'||a.origin!=='https://named.test')throw Error('anchor parsed URL components');
      a.port='8080';a.hostname='other.test';a.protocol='http';a.pathname='new/path';a.search='q=2';a.hash='section';
      if(a.href!=='http://other.test:8080/new/path?q=2#section'||String(a)!==a.href)throw Error('anchor URL component setters');
      const area=document.createElement('area');area.setAttribute('href','/map');
      if(area.pathname!=='/map'||area.host!=='named.test'||document.createElement('div').pathname!==undefined)throw Error('area URL scope');
      })();
    )JS");
    assert(!runtime.evaluate("const budgetForm=document.getElementById('owner');while(true){try{budgetForm.f}catch(error){}}", "named-loop.js"));
    assert(runtime.last_error().find("interrupted") != std::string::npos);
    evaluate(runtime, "let caughtAfterInterrupt=false;try{throw Error('ordinary')}catch(error){caughtAfterInterrupt=true}"
                      "if(!caughtAfterInterrupt||document.getElementById('owner').f.value!=='8')"
                      "throw Error('VM did not recover after named lookup interruption');");
}

int main()
{
    static_assert(sizeof(litehtml::string_id) == 4, "Interned DOM IDs retain their 32-bit ABI");
    FormsContainer container;
    auto document = parse("<!doctype html><html><head><style>.hidden{display:none}#outer::before{content:\"BEFORE\"}#outer::after{content:\"AFTER\"}</style></head>"
                          "<body><div id='outer'><button id='button'>Go</button></div></body></html>", container);
    BrowserScriptRuntime runtime;
    BrowserScriptHost host;
    std::string navigated, cookie;
    unsigned request_count = 0;
    std::vector<std::string> script_logs;
    host.log = [&](const std::string &message) { script_logs.push_back(message); };
    bool replaced = false;
    host.navigate = [&](const std::string &url, bool replace) { navigated = url; replaced = replace; };
    host.get_cookie = [&] { return cookie; };
    host.set_cookie = [&](const std::string &value) { cookie = value; };
    host.request = [&](const std::string &url, const std::string &) {
        ++request_count;
        BrowserScriptResponse response;
        response.status = 200; response.body = "{\"value\":\"中文\"}";
        response.final_url = url; response.content_type = "application/json";
        if (url.find("/redirect") != std::string::npos) response.final_url = "https://other.test/secret";
        return response;
    };
    runtime.attach(document, "https://site.test/home/index.html", host);
    assert(runtime.active());
    evaluate(runtime, R"JS(
      function check(ok, message){if(!ok)throw Error(message)}
      const samples=Array.from({length:64},()=>Math.random());check(samples.every(x=>x>=0&&x<1)&&new Set(samples).size===64,'kernel random adapter range and independent samples');
      check(typeof globalThis.__dispatch==='undefined','native dispatcher is private');
      check(new Event('click').isTrusted===false&&!new Event('click').bubbles&&!new Event('click').cancelable,'standard Event defaults are untrusted and nonbubbling/noncancelable');
      check(atob('aGVsbG8=')==='hello'&&btoa('hello')==='aGVsbG8=','base64 web APIs');
      check(/(\.js)$/.test('module.js')&&RegExp.$1==='.js','legacy RegExp captures');
      check('module.js'.replace(/(\.js)$/,()=>RegExp.$1)==='module.js','legacy captures in replace');
      check(localStorage instanceof Storage&&sessionStorage instanceof Storage,'Storage interface');
      Storage.prototype.setItem.call(localStorage,'key','value');check(localStorage.length===1&&localStorage.key(0)==='key'&&localStorage.getItem('key')==='value','Storage prototype methods');
      localStorage.other='named';check(localStorage.other==='named'&&Object.keys(localStorage).length===2,'Storage named properties');localStorage.clear();
      const modern = [1,2,3].map(x=>x*x); check(modern.join(',')==='1,4,9','ES arrow functions');
      check(getSelection()===document.getSelection()&&getSelection().rangeCount===0&&getSelection().toString()==='', 'initial document selection is empty');
      const selectionText=document.createElement('div');selectionText.innerHTML='<b>alpha</b><!--marker--><i>中文beta</i>';document.body.appendChild(selectionText);
      selectionText.lastChild.textContent='中文beta';
      const firstText=selectionText.firstChild.firstChild,lastText=selectionText.lastChild.firstChild;
      const selectedRange=document.createRange();selectedRange.setStart(firstText,2);selectedRange.setEnd(lastText,2);
      getSelection().addRange(selectedRange);check(getSelection().toString()==='pha中文'&&getSelection().anchorNode===firstText&&getSelection().focusOffset===2,'Range/Selection select actual DOM text');
      getSelection().setBaseAndExtent(lastText,2,firstText,2);check(getSelection().toString()==='pha中文'&&getSelection().anchorNode===lastText,'backward selection');
      getSelection().collapseToStart();check(getSelection().isCollapsed&&getSelection().toString()==='','collapse actual range');getSelection().removeAllRanges();selectionText.remove();
      const deadlineStart=performance.now();let deadlineNodes=0;while(performance.now()-deadlineStart<8&&deadlineNodes<256){const probe=document.createElement('i');document.body.appendChild(probe);probe.remove();deadlineNodes++}while(performance.now()-deadlineStart<8){}
      check(deadlineNodes>0&&performance.now()>deadlineStart,'performance clock advances during a synchronous bounded DOM benchmark');
      let saved=document.getElementById('outer');
      check(saved.childNodes.length===1&&saved.firstChild.id==='button','CSS pseudo-elements stay outside childNodes');
      check(saved.textContent==='Go'&&!saved.innerHTML.includes('BEFORE'),'pseudo-elements stay outside DOM text/HTML');
      check(!Array.from(saved.querySelectorAll('*')).some(n=>n.nodeName.startsWith('-TAG')),'pseudo-elements stay outside queries');
      const raw=document.createElement('script');raw.type='application/json';raw.id='raw-data';raw.textContent='{"url":"a&b<c"}';document.head.appendChild(raw);
      check(raw.innerHTML==='{"url":"a&b<c"}'&&JSON.parse(raw.innerHTML).url==='a&b<c','script raw-text innerHTML');

      const detached=document.createElement('div'); detached.innerHTML='<input id="query" name="wd" value="old">';
      saved.appendChild(detached.firstChild);
      const query=document.getElementById('query');query.value='中文 search';
      check(query.value==='中文 search','UTF-8 value');
      query.setAttribute('disabled','');check(query.disabled,'boolean attribute');
      query.removeAttribute('disabled');check(!query.disabled,'removeAttribute');
      const copy=query.cloneNode(true);check(copy.name==='wd'&&copy.value==='中文 search','clone attributes');
      saved.appendChild(copy);copy.remove();check(!copy.parentNode,'remove parent');
      const label=document.createElement('label');label.textContent='中文';saved.insertBefore(label,query);
      check(label.nextSibling===query&&label.firstChild.nodeType===3,'insert text');
      label.firstChild.nodeValue='更新';check(label.textContent==='更新','text node mutation');
      query.classList.add('hidden');check(query.matches('.hidden'),'class mutation');
      document.cookie='session=abc';check(document.cookie==='session=abc','cookie host');
      check(new URL('../s?wd=%E4%B8%AD%E6%96%87',document.URL).href==='https://site.test/s?wd=%E4%B8%AD%E6%96%87','relative URL');
      let calls=[];saved.addEventListener('click',()=>calls.push('capture'),true);
      saved.addEventListener('click',()=>calls.push('bubble'));
      const isolatedButton=document.getElementById('button');let isolation=[];
      isolatedButton.addEventListener('isolation',()=>{throw Error('expected listener exception')});
      isolatedButton.addEventListener('isolation',()=>isolation.push('second'));
      isolatedButton.setAttribute('onisolation','if (');document.body.addEventListener('isolation',()=>isolation.push('bubble'));
      check(isolatedButton.dispatchEvent(new Event('isolation',{bubbles:true}))&&isolation.join(',')==='second,bubble','listener and inline compilation exceptions preserve other handlers/default action');
      isolatedButton.addEventListener('cancel-throw',event=>{event.preventDefault();throw Error('expected after cancellation')});
      check(!isolatedButton.dispatchEvent(new Event('cancel-throw',{cancelable:true})),'exception does not erase cancellation');
      isolatedButton.addEventListener('stop-throw',event=>{event.stopImmediatePropagation();throw Error('expected after stop')});
      isolatedButton.addEventListener('stop-throw',()=>isolation.push('wrong'));
      isolatedButton.dispatchEvent(new Event('stop-throw'));check(!isolation.includes('wrong'),'exception preserves immediate propagation stop');
      const button=document.getElementById('button');button.addEventListener('click',event=>{calls.push('target');event.preventDefault()},{once:true});
      check(button.dispatchEvent(new Event('click',{bubbles:true,cancelable:true}))===false,'defaultPrevented');
      check(calls.join(',')==='capture,target,bubble','event capture and bubble');
      calls=[];check(button.dispatchEvent(new Event('click',{bubbles:true,cancelable:true}))===true,'once listener removed');
      check(calls.join(',')==='capture,bubble','listener order after once');
      button.setAttribute('onclick','return false');check(button.dispatchEvent(new Event('click',{bubbles:true,cancelable:true}))===false,'inline handler');
      let ready=false;document.addEventListener('DOMContentLoaded',()=>{ready=true});
      let timed=false;setTimeout(()=>{timed=true},5);
      let idleComplete=false;requestIdleCallback(deadline=>{const start=performance.now();while(deadline.timeRemaining()>0){}idleComplete=performance.now()>start&&deadline.timeRemaining()===0;});
      Promise.resolve('microtask').then(value=>{globalThis.promiseResult=value});
    )JS");
    assert(cookie == "session=abc" && runtime.take_dirty());
    assert(std::count_if(script_logs.begin(), script_logs.end(), [](const std::string &line) {
        return line.find("Uncaught event listener exception") != std::string::npos;
    }) >= 4);
    runtime.lifecycle("DOMContentLoaded");
    runtime.pump(1000);runtime.pump(1010);
    evaluate(runtime, "check(ready&&timed&&idleComplete&&promiseResult==='microtask','lifecycle, timer, real idle deadline, promises');");
    document->rebuild();document->render(800);
    auto query=document->root()->select_one("#query");
    assert(query&&query->css().get_display()==litehtml::display_none);
    evaluate(runtime,"query.classList.remove('hidden');check(saved===document.getElementById('outer'),'stable DOM identity');");
    document->rebuild();document->render(800);
    assert(query->css().get_display()!=litehtml::display_none);
    evaluate(runtime,"document.write('<p id=written>Dynamic</p>');check(document.getElementById('written').textContent==='Dynamic','document.write');");
    evaluate(runtime,"location.replace(location.href.replace('https://','http://'));");
    assert(navigated=="http://site.test/home/index.html"&&replaced);
    evaluate(runtime,"let exhausted=false;try{new Uint8Array(70*1024*1024)}catch(error){exhausted=true}check(exhausted,'memory limit');");
    assert(!runtime.evaluate("while(true){}", "unbounded.js"));
    evaluate(runtime,"check(1+1===2,'runtime recovers after interruption');");
    evaluate(runtime,R"JS(
      const mutations=[];const observer=new MutationObserver(records=>mutations.push(...records));
      observer.observe(saved,{subtree:true,childList:true,attributes:true,attributeOldValue:true,characterData:true,characterDataOldValue:true});
      const comment=document.createComment('SSR marker');saved.appendChild(comment);comment.nodeValue='hydrated';
      check(comment.nodeType===Node.COMMENT_NODE&&comment.nodeValue==='hydrated'&&comment.data==='hydrated','comment nodes');
      saved.setAttribute('data-test','first');saved.setAttribute('data-test','second');
      check(saved.attributes['data-test'].value==='second','named attribute collection');
      let resourceErrors=0;window.addEventListener('error',()=>resourceErrors++,true);
      document.createElement('div').dispatchEvent(new Event('error',{bubbles:false}));
      let xhrDone=false;const xhr=new XMLHttpRequest();xhr.responseType='json';xhr.onload=()=>{xhrDone=xhr.status===200&&xhr.response.value==='中文'};xhr.open('GET','/json');xhr.send();
      const blocked=new XMLHttpRequest();blocked.open('GET','https://evil.test/',false);blocked.send();check(blocked.status===0&&blocked.responseText==='','cross-origin XHR blocked');
      const post=new XMLHttpRequest();post.open('POST','/json',false);post.send('secret');check(post.status===0,'unsupported POST error');
      const redirected=new XMLHttpRequest();redirected.open('GET','/redirect',false);redirected.send();check(redirected.status===0&&redirected.responseText==='','cross-origin redirect body blocked');
      check(resourceErrors===0,'XHR/detached events do not propagate to window');
    )JS");
    // Run the later event-loop turn after the intervening real host work.
    runtime.pump(1000000);
    evaluate(runtime,R"JS(
      check(xhrDone,'same-origin XHR response');check(mutations.some(x=>x.type==='childList'&&x.addedNodes[0]===comment),'mutation child list');
      check(mutations.some(x=>x.type==='attributes'&&x.attributeName==='data-test'&&x.oldValue==='first'),'mutation attribute old value');
      check(mutations.some(x=>x.type==='characterData'&&x.oldValue==='SSR marker'),'mutation character data');observer.disconnect();
    )JS");
    assert(request_count==2);
    evaluate(runtime,"let nativeTrusted=false;query.addEventListener('focus',event=>{nativeTrusted=event.isTrusted});");
    runtime.dispatch(query,"focus");
    evaluate(runtime,"check(document.activeElement===query&&nativeTrusted,'native focus activeElement/trust');");
    // A timer created after a long script/fetch gap starts at creation time,
    // rather than the last event-loop pump. Keep native and pump time domains
    // independently controlled so this reproduces the old premature timeout.
    {
        unsigned long long native_clock = 5000;
        BrowserScriptHost clock_host;
        clock_host.monotonic_ms = [&] { return native_clock; };
        BrowserScriptRuntime clock_runtime;
        clock_runtime.attach(document, "https://site.test/clock", clock_host);
        clock_runtime.pump(100000);
        native_clock += 100; // Longer than the delay, before timer creation.
        evaluate(clock_runtime,"let lateTimer=false;setTimeout(()=>{lateTimer=true},10);");
        clock_runtime.pump(100100);
        evaluate(clock_runtime,"if(lateTimer)throw Error('new timer fired from a stale pump timestamp');");
        native_clock += 9;clock_runtime.pump(100109);
        evaluate(clock_runtime,"if(lateTimer)throw Error('new timer fired before its real deadline');");
        native_clock += 1;clock_runtime.pump(100110);
        evaluate(clock_runtime,"if(!lateTimer)throw Error('new timer missed its real deadline');");
        BrowserScriptRuntime first_pump_runtime;
        first_pump_runtime.attach(document, "https://site.test/first-pump", clock_host);
        native_clock += 100;
        evaluate(first_pump_runtime,"let firstTimer=false;setTimeout(()=>{firstTimer=true},10);");
        first_pump_runtime.pump(200000);
        evaluate(first_pump_runtime,"if(firstTimer)throw Error('first pump shifted away the remaining timer delay');");
        native_clock += 10;first_pump_runtime.pump(200010);
        evaluate(first_pump_runtime,"if(!firstTimer)throw Error('first pump mapping lost timer deadline');");
    }
    test_node_lifetime(container);
    test_raw_text_and_out_of_memory(container);
    test_dom_snapshots_and_native_events(container);
    test_native_microtasks(container);
    test_form_names_and_anchor_urls(container);
    assert(browser_parser_live_allocations()==0);
    std::puts("JavaScript, live DOM, events, timers, navigation and resource limits: PASS");
}
