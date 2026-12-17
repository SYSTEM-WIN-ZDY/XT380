// SPDX-License-Identifier: Apache-2.0
// A real GTK client of the guest desktop. All edits come from keyboard events.
#include <gtk/gtk.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static GtkWidget *editor, *password;
static const char *progress;
static const char *ready;
static enum { START, CHINESE, PASSWORD_FOCUS, PASSWORD, RETURN, ENGLISH, SELECT_ALL, REPLACE } stage;

// Closing each append publishes a small, complete record for the live ext4
// reader. Never put the contents of either entry into diagnostics.
static void mark(const char *name)
{
    FILE *file = fopen(progress, "a");
    if (!file || fprintf(file, "%s\n", name) < 0 || fclose(file) != 0) exit(2);
}

static void fail(const char *reason)
{
    mark(reason);
    exit(1);
}

static gboolean settled(gboolean matches)
{
    static gint64 since;
    if (!matches)
    {
        since = 0;
        return FALSE;
    }
    gint64 now = g_get_monotonic_time();
    if (!since) since = now;
    if (now - since < 350000) return FALSE;
    since = 0;
    return TRUE;
}

// A partial match is expected while the host is typing. A wrong prefix or
// a duplicated commit must fail even if the next operation would erase it.
static gboolean typed(GtkWidget *entry, const char *expected)
{
    const char *actual = gtk_entry_get_text(GTK_ENTRY(entry));
    if (!g_str_has_prefix(expected, actual)) fail("FAIL_EDIT");
    return settled(gtk_widget_has_focus(entry) && strcmp(actual, expected) == 0);
}

static gboolean check(gpointer unused)
{
    (void)unused;
    GtkEditable *field = GTK_EDITABLE(editor);
    gint start = 0, end = 0;
    switch (stage)
    {
    case START:
        if (!settled(gtk_widget_get_mapped(editor) && gtk_widget_has_focus(editor))) break;
        mark(ready);
        stage = CHINESE;
        break;
    case CHINESE:
        if (!typed(editor, "你好")) break;
        mark("CHINESE_OK");
        // Stay in Chinese mode. The same letters that would start a Pinyin
        // composition must go straight to this protected entry.
        gtk_widget_grab_focus(password);
        stage = PASSWORD_FOCUS;
        break;
    case PASSWORD_FOCUS:
        if (!settled(gtk_widget_has_focus(password))) break;
        mark("PASSWORD_FOCUS");
        stage = PASSWORD;
        break;
    case PASSWORD:
        if (!typed(password, "abc")) break;
        mark("PASSWORD_OK");
        gtk_entry_set_text(GTK_ENTRY(password), "");
        gtk_widget_grab_focus(editor);
        gtk_editable_set_position(field, -1);
        stage = RETURN;
        break;
    case RETURN:
        if (!typed(editor, "你好")) break;
        if (gtk_editable_get_selection_bounds(field, &start, &end) || gtk_editable_get_position(field) != 2)
            fail("FAIL_CARET");
        mark("EDITOR_FOCUS");
        stage = ENGLISH;
        break;
    case ENGLISH:
        if (!typed(editor, "你好xyz")) break;
        mark("ENGLISH_OK");
        stage = SELECT_ALL;
        break;
    case SELECT_ALL:
        if (strcmp(gtk_entry_get_text(GTK_ENTRY(editor)), "你好xyz")) fail("FAIL_SHORTCUT");
        if (!settled(gtk_widget_has_focus(editor) && gtk_editable_get_selection_bounds(field, &start, &end) &&
                     start == 0 && end == 5)) break;
        mark("SELECT_ALL_OK");
        stage = REPLACE;
        break;
    case REPLACE:
        if (!strcmp(gtk_entry_get_text(GTK_ENTRY(editor)), "你好xyz")) break;
        if (!typed(editor, "q")) break;
        mark("REPLACE_OK");
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

int main(int argc, char **argv)
{
    if (argc != 3 || (strcmp(argv[1], "x11") && strcmp(argv[1], "wayland"))) return 2;
    progress = argv[2];
    gboolean x11 = !strcmp(argv[1], "x11");
    ready = x11 ? "READY_X11" : "READY_WAYLAND";
    gdk_set_allowed_backends(argv[1]);
    if (!gtk_init_check(NULL, NULL)) fail("FAIL_GTK_INIT");
    const char *display = G_OBJECT_TYPE_NAME(gdk_display_get_default());
    if (strcmp(display, x11 ? "GdkX11Display" : "GdkWaylandDisplay")) fail("FAIL_BACKEND");

    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "Linux GTK 3 input test");
    gtk_window_set_default_size(GTK_WINDOW(window), 420, 170);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_container_add(GTK_CONTAINER(window), box);
    editor = gtk_entry_new();
    password = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(password), FALSE);
    gtk_entry_set_input_purpose(GTK_ENTRY(password), GTK_INPUT_PURPOSE_PASSWORD);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new("Text entry"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), editor, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new("Protected entry"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), password, FALSE, FALSE, 0);
    gtk_widget_show_all(window);
    gtk_widget_grab_focus(editor);
    g_timeout_add(50, check, NULL);
    gtk_main();
    return 0;
}
