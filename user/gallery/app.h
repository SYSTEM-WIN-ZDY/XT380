#pragma once

#include "../picturer/picturer_view.h"
#include "../xphoton/canvas.h"
#include "../xphoton/history.h"
#include "library.h"
#include <x3api.h>

namespace gallery {

enum Page
{
    PHOTOS,
    ALBUMS,
    DELETED
};
enum Command
{
    NONE,
    ALL_PHOTOS,
    SHOW_ALBUMS,
    SHOW_DELETED,
    IMPORT,
    NEW_ALBUM,
    SELECT,
    SORT,
    SEARCH_ALL,
    UP,
    RENAME,
    MOVE,
    DELETE_ITEMS,
    RESTORE,
    EMPTY_TRASH,
    REFRESH,
    BACK,
    PREVIOUS,
    NEXT,
    FIT,
    ACTUAL,
    ZOOM_OUT,
    ZOOM_IN,
    ROTATE,
    FLIP,
    CROP,
    APPLY_CROP,
    UNDO,
    REDO,
    SAVE_COPY,
    ACCEPT,
    CANCEL,
    DISCARD,
    SAVE_AND_LEAVE,
    SEARCH,
    FIELD,
    RETRY_ACCESS,
    TARGET_ROOT,
    OPEN_SELECTED,
    TILE_BASE   = 1000,
    TARGET_BASE = 50000
};
enum Modal
{
    NO_MODAL,
    CREATE_ALBUM,
    RENAME_ITEM,
    MOVE_ITEMS,
    CONFIRM_DELETE,
    CONFIRM_EMPTY,
    UNSAVED
};

struct Control
{
    int           command;
    xphoton::Rect rect;
    const char   *label;
    bool          enabled, active;
};

struct Tile
{
    unsigned      index;
    xphoton::Rect rect;
    bool          heading;
};

struct Thumbnail
{
    int            index, width, height;
    unsigned       stamp;
    PicturerPixel *pixels;
    bool           failed;
};

class App {
  public:
    HDLE     window;
    Library  library;
    int      width, height, language;
    Page     page;
    Modal    modal;
    bool     ready, repaint, multi, sort_names, search_all, search_focus, replace_text;
    bool     ctrl, shift, viewing, cropping, dragging, drag_moved;
    int      current, pressed, scroll, content_height, top, sidebar, nav_height;
    int      permission_error, deferred, move_scroll;
    unsigned granted, thumbnail_stamp;
    char     album[PATH_BYTES], query[256], input[PATH_BYTES], status[PATH_BYTES + 128], current_path[PATH_BYTES];
    char     pending_path[PATH_BYTES];
    char     pressed_path[PATH_BYTES];
    Control  controls[96];
    int      control_count;
    Tile    *tiles;
    unsigned tile_count, tile_capacity;
    xphoton::Rect    body, search_box, crop_rect;
    xphoton::Point   pointer, press_point, crop_start;
    double           drag_x, drag_y;
    PicturerView     view;
    PicturerPixel   *pixels, *stripe;
    size_t           stripe_capacity;
    xphoton::Canvas  edited;
    xphoton::History history;
    Thumbnail        thumbnails[64];

    App();
    ~App();
    bool                 initialize();
    void                 request_access();
    int                  authorize(unsigned access);
    void                 tick();
    void                 message(UINT64 type, UINT64 high, UINT64 low);
    void                 command(int command);
    void                 render();
    void                 layout();
    void                 rebuild_tiles();
    void                 rescan();
    void                 set_status(const char *text);
    void                 report(int result, const char *text);
    const char          *tr(const char *key, const char *fallback) const;
    unsigned             selected_count() const;
    int                  selected_item() const;
    const PicturerPixel *display_pixels() const;
    void                 reset_input();
    void                 update_ime();
    void add_control(int command, xphoton::Rect rect, const char *label, bool enabled = true, bool active = false);
    int  hit_control(int x, int y) const;
    Thumbnail *thumbnail(unsigned index);

  private:
    bool              scan_was_active;
    bool              scanning_status;
    uint64_t          search_due;
    void              clear_thumbnails();
    void              load_thumbnail();
    void              open_image(unsigned index);
    void              release_image();
    void              zoom(double scale, int x, int y);
    void              transform(int kind);
    bool              begin_edit();
    bool              save();
    void              leave(int command);
    void              show_modal(Modal kind);
    void              accept_modal();
    void              perform_batch(int action);
    void              key(UINT64 code);
    void              character(UINT64 packed);
    void              move_pointer(int x, int y);
    xphoton::Point image_point(int x, int y) const;
    App(const App &);
    App &operator=(const App &);
};

void receive_message(UINT64 type, UINT64 high, UINT64 low);
void process_messages(App &app);
void discard_input();

} // namespace gallery
