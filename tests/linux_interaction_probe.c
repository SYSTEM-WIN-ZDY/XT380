// SPDX-License-Identifier: Apache-2.0
// A signed-out, offline X11 workload. The host observes actual GTK redraws.
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <gtk/gtk.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HOME "/users/runtimeprobe/"
#define MAX_WRITERS 16

enum { READY, FIRST, SECOND, KEY, SCROLL, ACTIVE };
static const uint32_t colors[] = {0x117965, 0x2057e0, 0x2b97b3, 0xcf4054, 0x8042cc, 0x145d8b};
static int foreground, writers, burst, completed[MAX_WRITERS], files[MAX_WRITERS];
static int history, reads, lookups;
static unsigned view, selected, sequence, checked_pages, checked_paths;

static void store(int fd, const uint32_t record[64])
{
    // Reuse a single 256-byte block per file so a long test cannot fill the disk.
    if (pwrite(fd, record, 256, 0) != 256) _exit(3);
}

static gpointer write_loop(gpointer argument)
{
    int id = GPOINTER_TO_INT(argument);
    uint32_t record[64] = {0};
    for (;;)
    {
        ++record[0];
        store(files[id], record);
        g_atomic_int_inc(&completed[id]);
    }
    return NULL;
}

static void update(GtkWidget *window, unsigned next)
{
    // Only paint after the foreground write. Include worker progress in the
    // same record so the harness can verify that the background load ran.
    uint32_t record[64] = {++sequence, next};
    for (int i = 0; i < writers; ++i) record[i + 2] = g_atomic_int_get(&completed[i]);
    if (next == FIRST || next == SECOND)
    {
        for (int i = 0; i < lookups; ++i)
        {
            int fd = open(HOME ".interaction-pages", O_RDONLY);
            if (fd < 0 || close(fd) != 0) _exit(5);
            ++checked_paths;
        }
    }
    record[61] = checked_paths;
    // The two histories each fit into the clean page cache. Before painting
    // the selected pane, check every requested page, even on a repeat visit.
    if ((next == FIRST || next == SECOND) && reads)
    {
        uint32_t page[1024];
        for (int i = 0; i < reads; ++i)
        {
            unsigned index = (next - FIRST) * 64 + (i * 17 % 64);
            if (pread(history, page, sizeof(page), index * sizeof(page)) != sizeof(page) ||
                page[0] != index || page[1023] != ~index)
                _exit(4);
            ++checked_pages;
        }
    }
    record[62] = checked_pages;
    int writes = next == READY || next == ACTIVE ? 1 : burst;
    for (int i = 0; i < writes; ++i)
    {
        record[63] = i + 1;
        store(foreground, record);
    }
    view = next;
    if (next == FIRST || next == SECOND) selected = next;
    gtk_widget_queue_draw(window);
}

static gboolean draw(GtkWidget *window, cairo_t *cr, gpointer data)
{
    (void)window;
    (void)data;
    uint32_t rgb = colors[view];
    cairo_set_source_rgb(cr, (rgb >> 16) / 255., ((rgb >> 8) & 255) / 255., (rgb & 255) / 255.);
    cairo_paint(cr);
    cairo_set_source_rgb(cr, .91, .93, .96);
    cairo_rectangle(cr, 0, 0, 250, 640);
    cairo_fill(cr);
    for (unsigned row = FIRST; row <= SECOND; ++row)
    {
        double y = row == FIRST ? 80 : 260;
        cairo_set_source_rgb(cr, selected == row ? .62 : .85, .81, .95);
        cairo_rectangle(cr, 8, y, 234, 168);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, .25, .35, .5);
        cairo_rectangle(cr, 28, y + 58, 46, 46);
        cairo_rectangle(cr, 92, y + 65, 118, 10);
        cairo_rectangle(cr, 92, y + 88, 88, 7);
        cairo_fill(cr);
    }
    return TRUE;
}

static gboolean input(GtkWidget *window, GdkEvent *event, gpointer data)
{
    (void)data;
    if (view == READY)
    {
        // Start the load only after the host has seen the unoccluded window.
        if (event->type != GDK_BUTTON_PRESS || event->button.button != 1 || event->button.x < 250) return FALSE;
        for (int i = 0; i < writers; ++i)
            g_thread_unref(g_thread_new("write-loop", write_loop, GINT_TO_POINTER(i)));
        for (int i = 0; i < writers; ++i)
            while (!g_atomic_int_get(&completed[i])) g_usleep(1000);
        update(window, ACTIVE);
    }
    else if (event->type == GDK_BUTTON_PRESS && event->button.button == 1 && event->button.x < 250)
        update(window, event->button.y < 254 ? FIRST : SECOND);
    else if (event->type == GDK_KEY_PRESS && event->key.keyval == GDK_KEY_w)
        update(window, KEY);
    else if (event->type == GDK_SCROLL && !event->scroll.is_stop)
        update(window, SCROLL);
    else
        return FALSE;
    return TRUE;
}

int main(int argc, char **argv)
{
    if (argc != 6 || strcmp(argv[1], "x11")) return 2;
    writers = atoi(argv[2]);
    burst = atoi(argv[3]);
    reads = atoi(argv[4]);
    lookups = atoi(argv[5]);
    if (writers < 0 || writers > MAX_WRITERS || burst < 1 || burst > 256 || reads < 0 || reads > 4096 ||
        lookups < 0 || lookups > 512) return 2;
    if (reads && (history = open(HOME ".interaction-pages", O_RDONLY)) < 0) return 3;
    gdk_set_allowed_backends("x11");
    if (!gtk_init_check(NULL, NULL) || strcmp(G_OBJECT_TYPE_NAME(gdk_display_get_default()), "GdkX11Display"))
        return 2;
    foreground = open(HOME ".interaction-ui", O_CREAT | O_EXCL | O_RDWR, 0600);
    if (foreground < 0) return 3;
    for (int i = 0; i < writers; ++i)
    {
        char path[96];
        g_snprintf(path, sizeof(path), HOME ".interaction-worker-%d", i);
        files[i] = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (files[i] < 0) return 3;
    }
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "X11 interaction probe");
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(window), 960, 640);
    gtk_widget_add_events(window,
                          GDK_BUTTON_PRESS_MASK | GDK_KEY_PRESS_MASK | GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
    g_signal_connect(window, "draw", G_CALLBACK(draw), NULL);
    g_signal_connect(window, "event", G_CALLBACK(input), NULL);
    update(window, READY);
    gtk_widget_show_all(window);
    gtk_main();
    return 0;
}
