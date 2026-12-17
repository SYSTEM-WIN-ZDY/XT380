#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <vector>
#include <xpaint.h>
using UINT64=uint64_t; using INT64=int64_t; using UINT32=uint32_t; using HDLE=uint64_t;
using XCOLORA=uint32_t;
struct XTextRect { int x, y, width, height; };
enum { MSG_LBUTTON, MSG_ROLLER, MSG_CRL, MSG_RESIZE, MSG_MOVE, MSG_CHAR, MSG_SPCHAR };
enum { CM_FULL=1, CM_BODY=2, CM_CLOCK=4, CM_CONTENT=8, CM_WIFI_PASSWORD=16 };
static void xapi_Sleep(int) { assert(false); }
#include <cm_events.h>
static CmEventQueue events;
static HDLE handle=42, drawing_surface;
static UINT64 win_width=1280,win_height=768;
static unsigned pending_damage;
static XPaintControl frame_controls[XPAINT_MAX_CONTROLS];
static unsigned frame_control_count;
static bool frame_controls_valid;
static XCOLORA *ctrlmenu_background_cache;
static XCOLORA *background_region_cache;
static size_t background_region_capacity;
static int cindex=3,g_ctrlmenu_language,g_scroll_y;
static bool about_memory_show_mb,dont_refresh;
static UINT64 charbox_input_id;
static unsigned begins,commits,cancels,headers,clocks,sidebars,pages,control_batches,inputs_committed;
static unsigned wifi_password_paints;
static bool wifi_modal;
static bool fail_begin,fail_controls,fail_commit;
struct Region { int x1,y1,x2,y2; };
static std::vector<Region> copies,damages;
static void init_ctrlmenu_background_cache()
{
    if (ctrlmenu_background_cache) return;
    ctrlmenu_background_cache=(XCOLORA *)malloc(win_width*win_height*sizeof(XCOLORA));
    assert(ctrlmenu_background_cache);
    for (UINT64 i=0;i<win_width*win_height;++i) ctrlmenu_background_cache[i]=(XCOLORA)i;
}
static void xapi_WriteBufferA(HDLE target,int x,int y,int w,int h,XCOLORA *pixels)
{
    assert(target==77 && drawing_surface==77);
    copies.push_back({x,y,x+w,y+h});
    for (int row=0;row<h;++row)
        for (int col=0;col<w;++col)
            assert(pixels[row*w+col]==(XCOLORA)((y+row)*win_width+x+col));
}
static INT64 xapi_BeginPaint(HDLE window,UINT64 w,UINT64 h)
{ assert(window==handle && w==win_width && h==win_height); ++begins; return fail_begin?-11:77; }
static INT64 xapi_EndPaint(HDLE window,HDLE surface)
{ assert(window==handle && surface==77); ++commits; return fail_commit?-11:0; }
static void xapi_CancelPaint(HDLE window,HDLE surface)
{ assert(window==handle && surface==77); ++cancels; }
static void xapi_RefreshPartWindow(HDLE surface,int x1,int y1,int x2,int y2)
{ assert(surface==77); damages.push_back({x1,y1,x2,y2}); }
static int read_settings_language() { return 0; }
static bool read_settings_bool(const char *,bool b) { return b; }
static void paint_header() { ++headers; }
static void paint_clock() { ++clocks; }
static void draw_mainpage() { ++pages; }
static void draw_app_showcase() { ++pages; }
static void draw_setting(bool sidebar) { ++pages; sidebars+=sidebar; }
static void ctrlmenu_settings_sync_inputs() {}
static void ctrlmenu_settings_prepare_data(bool) {}
static void ctrlmenu_settings_controls_committed() { ++inputs_committed; }
static void paint_input_dialog() {}
static bool cm_account_modal_active() { return false; }
static void cm_account_paint() {}
static bool cm_wifi_modal_active() { return wifi_modal; }
static void cm_wifi_modal_paint() {}
static bool cm_wifi_password_paint(int &x,int &y,int &width,int &height)
{
    assert(wifi_modal && drawing_surface==77);
    ++wifi_password_paints;
    x=420; y=300; width=400; height=107;
    return true;
}
static void cm_wifi_modal_committed() {}
static UINT64 ctrlmenu_clock_ns() { return 1234; }
static INT64 xapi_PaintControls(HDLE window,HDLE surface,XPaintControl *,unsigned)
{ assert(window==handle && surface==77); ++control_batches; return fail_controls?-12:0; }
static void cm_clamp_scroll() { if(g_scroll_y<0)g_scroll_y=0; if(g_scroll_y>1000)g_scroll_y=1000; }
#include <ctrlmenu_functions.inc>
static void reset()
{
    pending_damage=0; begins=commits=cancels=headers=clocks=sidebars=pages=control_batches=inputs_committed=0;
    wifi_password_paints=0; wifi_modal=false;
    copies.clear(); damages.clear(); fail_begin=fail_controls=fail_commit=false;
}
int main()
{
    reset(); draw_background_time(); ctrlmenu_render_pending();
    assert(begins==1 && commits==1 && pages==0 && control_batches==0 && clocks==1 && headers==0);
    assert(copies.size()==1 && copies[0].x1==690 && copies[0].y1==0 && copies[0].x2==1256 && copies[0].y2==116);
    assert(inputs_committed==0);
    reset();
    for(unsigned i=0;i<10;++i)ctrlmenu_MessagePrcor(MSG_ROLLER,(UINT64)-1,0);
    assert(pages==0 && begins==0 && events.count==1);
    CmEvent event; assert(events.pop(&event) && (INT64)event.high==-10);
    ctrlmenu_settings_scroll((int)event.high); ctrlmenu_render_pending();
    assert(commits==1 && pages==1 && headers==0 && sidebars==0 && control_batches==1);
    assert(copies.size()==1 && copies[0].x1==400 && copies[0].y1==121);
    reset(); draw_background(); draw_background_body(); draw_background_time(); ctrlmenu_render_pending();
    assert(commits==1 && headers==1 && pages==1 && clocks==1 && copies.size()==1 && copies[0].y1==0);
    reset(); fail_begin=true; draw_background_body(); ctrlmenu_render_pending();
    assert(pending_damage==CM_BODY && commits==0 && pages==0);
    fail_begin=false; ctrlmenu_render_pending(); assert(pending_damage==0 && commits==1);
    reset(); fail_controls=true; draw_background_body(); ctrlmenu_render_pending();
    assert(cancels==1 && commits==0 && pending_damage==CM_BODY && inputs_committed==0);
    fail_controls=false; ctrlmenu_render_pending(); assert(inputs_committed==1 && pending_damage==0);
    reset(); fail_commit=true; draw_background_body(); ctrlmenu_render_pending();
    assert(pending_damage==CM_BODY && inputs_committed==0 && drawing_surface==0);
    fail_commit=false; ctrlmenu_render_pending(); assert(pending_damage==0 && inputs_committed==1);
    reset(); draw_background_body(); draw_background_time(); ctrlmenu_render_pending();
    assert(commits==1 && clocks==1 && pages==1 && copies.size()==2 && damages.size()==2);
    reset(); wifi_modal=true; fail_commit=true;
    ctrlmenu_invalidate(CM_WIFI_PASSWORD | CM_CLOCK); ctrlmenu_render_pending();
    assert(pending_damage==(CM_WIFI_PASSWORD | CM_CLOCK) && wifi_password_paints==1 && !pages);
    fail_commit=false; ctrlmenu_render_pending();
    assert(pending_damage==CM_CLOCK && wifi_password_paints==2 && !control_batches && !inputs_committed);
    assert(copies.empty() && damages.size()==2 && damages[1].x1==420 && damages[1].y2==407);
    ctrlmenu_render_pending(); assert(!pending_damage && clocks==1 && !pages);
    // Clamping makes reversed events different from simply cancelling their deltas.
    g_scroll_y=0; ctrlmenu_MessagePrcor(MSG_ROLLER,1,0); ctrlmenu_MessagePrcor(MSG_ROLLER,(UINT64)-1,0);
    assert(events.count==2);
    while(events.pop(&event))ctrlmenu_settings_scroll((int)event.high);
    assert(g_scroll_y==54);
    reset(); dont_refresh=true; ctrlmenu_settings_scroll(-1); assert(!pending_damage); dont_refresh=false;
    reset(); win_width=800; draw_background_time(); ctrlmenu_render_pending();
    assert(!pending_damage && begins==1 && clocks==1); // Narrow headers still paint the shortened time.
    assert(copies.size()==1 && copies[0].x1==690 && copies[0].x2==776);
    reset(); win_width=700; draw_background_time(); ctrlmenu_render_pending();
    assert(!pending_damage && begins==0); // No retry loop when the clock rectangle is outside the window.
    free(ctrlmenu_background_cache); free(background_region_cache);
    std::puts("clock=local scroll=coalesced partial_damage=bounded failed_frames=retried reversal_order=passed");
}
