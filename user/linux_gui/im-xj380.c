// SPDX-License-Identifier: Apache-2.0
// GTK 3 input module for the local Linux desktop runtime. The native XJ380
// service owns preedit and candidates. Only confirmed text reaches GTK.
#include <stdbool.h>
#include <string.h>
#include <gtk/gtk.h>
#include <glib-unix.h>
#include <gdk/gdkx.h>
#include <X11/Xatom.h>
#include <unistd.h>
#include "../xapi/include/ime_utf8.h"

typedef struct
{
    GtkIMContextSimple parent;
    GdkWindow *client;
    Window target, reply;
    guint32 control;
    gboolean focused;
    GdkRectangle caret;
} XjContext;

typedef GtkIMContextSimpleClass XjContextClass;
G_DEFINE_DYNAMIC_TYPE(XjContext, xj_context, GTK_TYPE_IM_CONTEXT_SIMPLE)

// Electron can own the GDK display's event queue. Use a separate connection
// for the IM reply window and dispatch its fd on GTK's main context. There
// is one keyboard focus and at most one connection for the module.
static Display *channel;
static Atom protocol;
static GSource *channel_watch;
static XjContext *active;
static guint32 next_control;

static gboolean protected_field(XjContext *self)
{
    GtkInputPurpose purpose = GTK_INPUT_PURPOSE_FREE_FORM;
    g_object_get(self, "input-purpose", &purpose, NULL);
    return purpose == GTK_INPUT_PURPOSE_PASSWORD || purpose == GTK_INPUT_PURPOSE_PIN;
}

static void receive_commit(const XClientMessageEvent *msg)
{
    XjContext *self = active;
    if (!self || msg->type != ClientMessage || msg->window != self->reply || msg->message_type != protocol ||
        msg->format != 32 || (guint32)msg->data.l[0] != self->target ||
        (guint32)msg->data.l[1] != self->control || !self->focused || protected_field(self))
        return;

    guint32 packed = (guint32)msg->data.l[2];
    char text[5] = {0};
    memcpy(text, &packed, sizeof(packed));
    size_t length = ime_utf8_scalar_bytes(text, sizeof(packed));
    if (length && ime_utf8_pack(text, length) == packed)
    {
        // A commit handler can synchronously move focus or destroy its widget.
        g_object_ref(self);
        g_signal_emit_by_name(self, "commit", text);
        g_object_unref(self);
    }
}

static gboolean read_channel(gint fd, GIOCondition condition, gpointer data)
{
    (void)fd;
    (void)data;
    if (condition & (G_IO_HUP | G_IO_ERR | G_IO_NVAL))
    {
        g_clear_pointer(&channel_watch, g_source_unref);
        return G_SOURCE_REMOVE;
    }
    while (XPending(channel))
    {
        XEvent event;
        XNextEvent(channel, &event);
        receive_commit(&event.xclient);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean open_channel(GdkDisplay *gdk)
{
    if (channel) return channel_watch && !strcmp(DisplayString(channel), gdk_display_get_name(gdk));
    channel = XOpenDisplay(gdk_display_get_name(gdk));
    if (!channel) return FALSE;
    protocol = XInternAtom(channel, "_XJ380_IME_V1", True);
    if (!protocol)
    {
        XCloseDisplay(channel);
        channel = NULL;
        return FALSE;
    }
    // A Chromium UI thread may run a private GMainContext. Attaching to the
    // process default leaves commits unread even while the UI is responsive.
    channel_watch = g_unix_fd_source_new(ConnectionNumber(channel), G_IO_IN | G_IO_HUP | G_IO_ERR);
    g_source_set_callback(channel_watch, G_SOURCE_FUNC(read_channel), NULL, NULL);
    g_source_attach(channel_watch, g_main_context_get_thread_default());
    return TRUE;
}

static void send_context(XjContext *self, gboolean enabled)
{
    XEvent event = {0};
    XClientMessageEvent *msg = &event.xclient;
    msg->type = ClientMessage;
    msg->window = self->target;
    msg->message_type = protocol;
    msg->format = 32;
    msg->data.l[0] = self->reply;
    msg->data.l[1] = self->control;
    msg->data.l[2] = self->caret.x;
    msg->data.l[3] = (long)self->caret.y + self->caret.height;
    msg->data.l[4] = enabled;
    XSendEvent(channel, DefaultRootWindow(channel), False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
    XFlush(channel);
}

static void withdraw(XjContext *self)
{
    if (!self->reply) return;
    if (channel_watch)
    {
        send_context(self, FALSE);
        XDestroyWindow(channel, self->reply);
        XFlush(channel);
    }
    active = NULL;
    self->reply = self->target = None;
    self->control = 0;
}

// Electron may defer set_client_window until its first raw key. Check that
// the focused top-level actually belongs to this process before using it.
static Window focused_toplevel(GdkDisplay *gdk)
{
    Display *display = gdk_x11_display_get_xdisplay(gdk);
    int revert, format;
    Window target = None;
    XGetInputFocus(display, &target, &revert);
    if (target == None || target == PointerRoot) return None;
    Atom property = XInternAtom(display, "_NET_WM_PID", True), actual;
    if (!property) return None;
    unsigned long count, after;
    unsigned char *value = NULL;
    gdk_x11_display_error_trap_push(gdk);
    int status = XGetWindowProperty(display, target, property, 0, 1, False, XA_CARDINAL,
                                    &actual, &format, &count, &after, &value);
    int error = gdk_x11_display_error_trap_pop(gdk);
    gboolean owned = !error && status == Success && actual == XA_CARDINAL && format == 32 && count == 1 &&
                     value && *(unsigned long *)value == (unsigned long)getpid();
    if (value) XFree(value);
    return owned ? target : None;
}

static void publish(XjContext *self)
{
    GdkDisplay *gdk = self->client ? gdk_window_get_display(self->client) : gdk_display_get_default();
    if (!self->focused || !GDK_IS_X11_DISPLAY(gdk) || gdk_display_is_closed(gdk) || protected_field(self))
    {
        withdraw(self);
        return;
    }
    Window target = None;
    if (self->client && !gdk_window_is_destroyed(self->client))
        target = gdk_x11_window_get_xid(gdk_window_get_toplevel(self->client));
    else if (!self->client)
        target = self->reply ? self->target : focused_toplevel(gdk);
    if (self->target != target) withdraw(self);
    if (!target) return;

    if (!self->reply)
    {
        if (!open_channel(gdk)) return;
        if (active) withdraw(active);
        self->target = target;
        self->reply = XCreateSimpleWindow(channel, DefaultRootWindow(channel), 0, 0, 1, 1, 0, 0, 0);
        if (!++next_control) ++next_control;
        self->control = next_control;
        active = self;
    }
    if (channel_watch) send_context(self, TRUE);
}

static void field_changed(GObject *object, GParamSpec *spec, gpointer data)
{
    (void)spec;
    (void)data;
    publish((XjContext *)object);
}

static void set_client(GtkIMContext *context, GdkWindow *window)
{
    XjContext *self = (XjContext *)context;
    GtkIMContextClass *parent = GTK_IM_CONTEXT_CLASS(xj_context_parent_class);
    if (parent->set_client_window) parent->set_client_window(context, window);
    g_set_object(&self->client, window);
    if (window) publish(self);
    else withdraw(self);
}

static void focus_in(GtkIMContext *context)
{
    XjContext *self = (XjContext *)context;
    self->focused = TRUE;
    publish(self);
}

static void focus_out(GtkIMContext *context)
{
    XjContext *self = (XjContext *)context;
    self->focused = FALSE;
    withdraw(self);
}

static void set_caret(GtkIMContext *context, GdkRectangle *area)
{
    XjContext *self = (XjContext *)context;
    self->caret = *area;
    publish(self);
}

static void reset(GtkIMContext *context)
{
    XjContext *self = (XjContext *)context;
    withdraw(self);
    GTK_IM_CONTEXT_CLASS(xj_context_parent_class)->reset(context);
    if (self->focused) publish(self);
}

static void dispose(GObject *object)
{
    XjContext *self = (XjContext *)object;
    self->focused = FALSE;
    withdraw(self);
    g_clear_object(&self->client);
    G_OBJECT_CLASS(xj_context_parent_class)->dispose(object);
}

static void xj_context_class_init(XjContextClass *klass)
{
    GtkIMContextClass *im = GTK_IM_CONTEXT_CLASS(klass);
    im->set_client_window = set_client;
    im->focus_in = focus_in;
    im->focus_out = focus_out;
    im->set_cursor_location = set_caret;
    im->reset = reset;
    G_OBJECT_CLASS(klass)->dispose = dispose;
}

static void xj_context_class_finalize(XjContextClass *klass) { (void)klass; }

static void xj_context_init(XjContext *self)
{
    g_signal_connect(self, "notify::input-purpose", G_CALLBACK(field_changed), NULL);
}

G_MODULE_EXPORT void im_module_init(GTypeModule *module) { xj_context_register_type(module); }

G_MODULE_EXPORT void im_module_exit(void)
{
    if (channel_watch)
    {
        g_source_destroy(channel_watch);
        g_clear_pointer(&channel_watch, g_source_unref);
    }
    if (channel) XCloseDisplay(channel);
    channel = NULL;
}

G_MODULE_EXPORT void im_module_list(const GtkIMContextInfo ***contexts, guint *count)
{
    static const GtkIMContextInfo info = {"xj380", "XJ380", "", "", "*"};
    static const GtkIMContextInfo *entries[] = {&info};
    *contexts = entries;
    *count = G_N_ELEMENTS(entries);
}

G_MODULE_EXPORT GtkIMContext *im_module_create(const gchar *id)
{
    if (g_strcmp0(id, "xj380") != 0) return NULL;
    return g_object_new(xj_context_get_type(), NULL);
}
