#pragma once

#include <stdint.h>
#include <xj380_i18n.h>

extern HDLE handle;

extern UINT64 win_width;
extern UINT64 win_height;

extern int cindex;
extern int setting_cindex;
extern bool about_memory_show_mb;

extern bool exit_cm;

struct RunfileSettings_Item
{
    char exname[10];
    char describe[128];  // 描述
    char runpath[256];  // 打开方式
};

struct RunfileSettings_Format
{
    RunfileSettings_Item items[1024];
};

void draw_background();
void draw_background_body();
void draw_background_time();
void init_ctrlmenu_background_cache();
void process_left_key(int x, int y);
void draw_mainpage();
void ctrlmenu_format_memory(char *buffer, size_t size, uint64_t memory_kib, bool show_mb);
void draw_app_showcase();
void draw_setting(bool sidebar = true);
bool ctrlmenu_handle_mainpage_click(int x, int y);
bool ctrlmenu_handle_app_showcase_click(int x, int y);
void ctrlmenu_settings_init();
void ctrlmenu_settings_hide_controls();
bool ctrlmenu_settings_handle_click(int x, int y);
bool ctrlmenu_settings_handle_control(UINT64 id, UINT64 data);
void ctrlmenu_settings_scroll(int delta);
void delete_input_box(bool save);

void change_setting_apps(int id);

void change_setting_background();
void change_setting_ctrlmenu_background();
void change_settings_background_path(const char *path);
void change_settings_ctrlmenu_background_path(const char *path);
void set_background_file_path(const char *path);
void set_ctrlmenu_background_file_path(const char *path);
bool read_settings_bool(const char *name, bool default_value);
int read_settings_dock_alpha(const char *name);
bool change_settings_bool(const char *name, bool value);
bool change_settings_number(const char *name, int value);
bool read_settings_dynamic_value(const char *name, char *buffer, size_t size);

int read_settings_time_offset();
void change_clock_hour_offset(int value);
void change_clock_offset_minutes(int value);
int read_settings_language();
void change_settings_language(int language);
char *get_background_file_path();
char *get_ctrlmenu_background_file_path();

// Only the main thread mutates UI state or owns an active paint surface.
enum CmDamage { CM_FULL = 1, CM_BODY = 2, CM_CLOCK = 4, CM_CONTENT = 8, CM_WIFI_PASSWORD = 16 };
void ctrlmenu_invalidate(unsigned damage);
void ctrlmenu_render_pending();
HDLE ctrlmenu_draw_handle();
UINT64 ctrlmenu_clock_ns();
extern bool dont_refresh;
XPaintControl *ctrlmenu_control(unsigned type, UINT64 key, int x, int y, const char *text = NULL);
void ctrlmenu_reset_controls();
UINT64 ctrlmenu_control_id(UINT64 key);
void ctrlmenu_settings_sync_inputs();
void ctrlmenu_settings_controls_committed();
void ctrlmenu_settings_prepare_data(bool reload);
bool ctrlmenu_settings_network_visible();

// Password input lives only in this application's masked modal, not native
// text-control buffers or the general settings editor.
void cm_account_refresh();
bool cm_account_resolve(const char *key, char *buffer, size_t capacity);
bool cm_account_modal_active();
bool cm_account_stale_event(UINT64 timestamp);
void cm_account_open();
void cm_account_close();
void cm_account_tick(UINT64 now);
bool cm_account_event(UINT64 type, UINT64 high, UINT64 low);
void cm_account_paint();

bool cm_wifi_tick(UINT64 now, bool visible);
int cm_wifi_height();
void cm_wifi_draw(int y, int left, int right, int top, int bottom);
bool cm_wifi_control(UINT64 id);
bool cm_wifi_modal_active();
bool cm_wifi_stale_event(UINT64 timestamp);
bool cm_wifi_modal_event(UINT64 type, UINT64 id, UINT64 value);
void cm_wifi_modal_paint();
bool cm_wifi_password_paint(int &x, int &y, int &width, int &height);
void cm_wifi_modal_committed();
void cm_wifi_modal_close();
