#pragma once

#include <stdint.h>

#define XJ380_SHORTCUT_PATH_MAX 1024
#define XJ380_SHORTCUT_FILE_MAX 16384
#define XJ380_SHORTCUT_MAX_HOPS 8

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XShortcutInfo
{
    char path[XJ380_SHORTCUT_PATH_MAX];
    char icon[XJ380_SHORTCUT_PATH_MAX];
} XShortcutInfo;

int xj380_is_shortcut(const char *path);
// Display text only: never use the result for filesystem operations.
int xj380_shortcut_label(const char *name, char *out, uint64_t capacity);
// Read one link; relative fields are anchored at the link's directory.
// Invalid Icon fields leave icon empty without invalidating a usable Path.
int xj380_read_shortcut(const char *path, XShortcutInfo *out);
// Write absolute JSON fields to a new .jlo, without replacing an existing item.
// A failed write removes the incomplete file. Returns zero or a negative errno.
int xj380_create_shortcut(const char *path, const char *target, const char *icon);
// Replace an existing regular .jlo via a synced sibling temporary file.
// Relative fields use the shortcut's directory. Missing targets can be repaired later.
// expected, when non-NULL, rejects edits made by another properties window (-EAGAIN).
int xj380_update_shortcut(const char *path, const char *target, const char *icon, const XShortcutInfo *expected);
// Resolve at most MAX_HOPS links, validating the final regular file/directory.
int xj380_resolve_shortcut(const char *path, char *out, uint64_t capacity);
const char *xj380_shortcut_error(int error);

// Main UI thread only. Returns 1 for a shortcut (including a fallback icon),
// 0 for another extension. Cached RGBA is blended over the current background
// with a lower-left arrow badge, including when the icon uses a fallback.
int  xj380_draw_shortcut_icon(uint64_t handle, int32_t x, int32_t y, uint32_t size, const char *path);
// Draw from memory during a slow file operation. An uncached shortcut uses
// the fallback icon until the next ordinary draw can load it.
int  xj380_draw_cached_shortcut_icon(uint64_t handle, int32_t x, int32_t y, uint32_t size, const char *path);
void xj380_clear_shortcut_icons(void);
// Poll cached source/image stamps without decoding or changing the cache.
// A true result asks the caller to clear the cache and repaint on its UI thread.
int  xj380_shortcut_icons_changed(void);

#ifdef __cplusplus
}
#endif
