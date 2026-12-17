#define main browser_existing_harness_entry
#include "browser_app_harness.cpp"
#undef main

int main()
{
    BrowserApp app;
    app.window_ = 1;
    routed_responses.clear();
    response_body = "<!doctype html><html><head><style>body{margin:0}"
        "#menu{display:inline-flex;align-items:center;justify-content:center;width:44px;height:44px;"
        "padding:0;border:0;background:transparent}"
        "#icon{display:flex;flex-direction:column;gap:6px;width:24px;height:18px}"
        "#icon i{display:block;width:24px;height:2px;background:#123456}"
        "</style></head><body><button id='menu' type='button' aria-label='Open menu'>"
        "<span id='icon'><i></i><i></i></span></button><button id='plain' type='button'>Plain</button>"
        "<script>var heldMenu=document.getElementById('menu');heldMenu.addEventListener('click',function(){"
        "document.body.setAttribute('data-clicked','yes')})</script></body></html>";
    app.navigate_to("https://buttons.test/");
    app.load_current_url();
    const auto menu = app.document_->root()->select_one("#menu");
    const auto plain = app.document_->root()->select_one("#plain");
    const auto icon = app.document_->root()->select_one("#icon");
    const auto bar = app.document_->root()->select_one("#icon i");
    assert(menu && plain && icon && bar && !menu->is_replaced() && plain->is_replaced());
    const auto box = menu->get_placement(), icon_box = icon->get_placement(), bar_box = bar->get_placement();
    assert(std::abs(box.width - 44) < .1f && std::abs(box.height - 44) < .1f);
    assert(std::abs(icon_box.width - 24) < .1f && std::abs(bar_box.width - 24) < .1f);
    assert(std::abs(bar_box.height - 2) < .1f && icon_box.x >= box.x && icon_box.right() <= box.right());
    app.render();
    // Hit a real descendant, then follow the native form activation path.
    app.process_pointer_click(app.content_x() + bar_box.x + 2, app.content_y() + bar_box.y + 1);
    assert(std::string(app.document_->root()->select_one("body")->get_attr("data-clicked", "")) == "yes");
    assert(!app.load_pending_ && app.current_url_ == "https://buttons.test/");
    assert(app.script_runtime_->evaluate("if(heldMenu!==document.getElementById('menu'))throw Error('button replaced')"));
    assert(app.script_runtime_->evaluate("heldMenu.textContent='Plain again'"));
    app.sync_script_document();
    assert(menu->is_replaced() && menu == app.document_->root()->select_one("#menu"));
    assert(app.script_runtime_->evaluate("heldMenu.innerHTML='<span id=icon><i></i><i></i></span>'"));
    app.sync_script_document();
    assert(!menu->is_replaced() && app.document_->root()->select_one("#icon i")->get_placement().height == 2);
    std::puts("Composite buttons: real icon layout, native activation and stable DOM identity PASS");
}
