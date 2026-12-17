// SPDX-License-Identifier: Apache-2.0
// Real GLX client. An enumerated extension or software renderer cannot pass.
#define _POSIX_C_SOURCE 200809L
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <GL/gl.h>
#include <GL/glx.h>
#include <GL/glxext.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int protocol_error;

static int xerror(Display *display, XErrorEvent *event)
{
    char message[256];
    XGetErrorText(display, event->error_code, message, sizeof(message));
    fprintf(stderr, "X11_GLX_XERROR code=%u request=%u minor=%u text=%s\n", event->error_code,
            event->request_code, event->minor_code, message);
    protocol_error = event->error_code;
    return 0;
}

static void fail(const char *stage)
{
    fprintf(stderr, "X11_GLX_FAIL stage=%s errno=%d xerror=%d\n", stage, errno, protocol_error);
    exit(1);
}

static bool extension(Display *display, const char *name)
{
    int opcode, event, error;
    return XQueryExtension(display, name, &opcode, &event, &error) != 0;
}

static uint64_t hash_bytes(const unsigned char *bytes, size_t count)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < count; ++i) hash = (hash ^ bytes[i]) * UINT64_C(1099511628211);
    return hash;
}

static bool software(const char *renderer)
{
    char lower[512];
    size_t n = strlen(renderer);
    if (n >= sizeof(lower)) return true;
    for (size_t i = 0; i <= n; ++i)
        lower[i] = renderer[i] >= 'A' && renderer[i] <= 'Z' ? renderer[i] + 'a' - 'A' : renderer[i];
    return strstr(lower, "llvmpipe") || strstr(lower, "softpipe") || strstr(lower, "swrast") ||
           strstr(lower, "software") || strstr(lower, "swiftshader");
}

int main(int argc, char **argv)
{
    bool virgl_control = argc == 2 && !strcmp(argv[1], "--virgl-software-host-control");
    bool software_control = virgl_control || (argc == 2 && !strcmp(argv[1], "--software-control"));
    if (argc > 1 && !software_control) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    Display *display = XOpenDisplay(NULL);
    if (!display) fail("XOpenDisplay");
    XSetErrorHandler(xerror);
    bool glx = extension(display, "GLX"), dri3 = extension(display, "DRI3");
    bool present = extension(display, "Present"), xinput = extension(display, "XInputExtension");
    bool xfixes = extension(display, "XFIXES");
    printf("X11_CAPABILITIES glx=%u dri3=%u present=%u xinput=%u xfixes=%u\n",
           glx, dri3, present, xinput, xfixes);
    if (!glx) fail("GLX-extension-unavailable");
    int major = 0, minor = 0;
    if (!glXQueryVersion(display, &major, &minor) || major < 1 || (major == 1 && minor < 3))
        fail("glXQueryVersion");
    printf("X11_GLX_VERSION=%d.%d\n", major, minor);
    int screen = DefaultScreen(display);
    const int attributes[] = {GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
                              GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR,
                              GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
                              GLX_DOUBLEBUFFER, True, None};
    int count = 0;
    GLXFBConfig *configs = glXChooseFBConfig(display, screen, attributes, &count);
    if (!configs || count <= 0) fail("glXChooseFBConfig");
    XVisualInfo *visual = glXGetVisualFromFBConfig(display, configs[0]);
    if (!visual) fail("glXGetVisualFromFBConfig");
    // Cover legacy context creation used by small GLX clients separately from
    // the modern Core context which GLFW/LWJGL will need.
    GLXContext legacy = glXCreateContext(display, visual, NULL, True);
    XSync(display, False);
    if (!legacy || protocol_error) fail("glXCreateContext");
    glXDestroyContext(display, legacy);
    PFNGLXCREATECONTEXTATTRIBSARBPROC create = (PFNGLXCREATECONTEXTATTRIBSARBPROC)
        glXGetProcAddressARB((const GLubyte *)"glXCreateContextAttribsARB");
    if (!create) fail("glXCreateContextAttribsARB-entry");
    const int core_attributes[] = {GLX_CONTEXT_MAJOR_VERSION_ARB, 3, GLX_CONTEXT_MINOR_VERSION_ARB, 2,
                                   GLX_CONTEXT_PROFILE_MASK_ARB, GLX_CONTEXT_CORE_PROFILE_BIT_ARB, None};
    GLXContext context = create(display, configs[0], NULL, True, core_attributes);
    XSync(display, False);
    if (!context || protocol_error) fail("glXCreateContextAttribsARB");
    Colormap colormap = XCreateColormap(display, RootWindow(display, screen), visual->visual, AllocNone);
    XSetWindowAttributes window_attributes = {0};
    window_attributes.colormap = colormap;
    window_attributes.event_mask = StructureNotifyMask | ExposureMask | KeyPressMask;
    Window window = XCreateWindow(display, RootWindow(display, screen), 80, 80, 320, 240, 0, visual->depth,
                                  InputOutput, visual->visual, CWColormap | CWEventMask, &window_attributes);
    if (!window) fail("XCreateWindow");
    XStoreName(display, window, software_control ? "XJ380 GLX Core software control" : "XJ380 GLX Core hardware probe");
    unsigned long process = (unsigned long)getpid();
    Atom pid_atom = XInternAtom(display, "_NET_WM_PID", False);
    XChangeProperty(display, window, pid_atom, 6 /* XA_CARDINAL */, 32, PropModeReplace,
                    (const unsigned char *)&process, 1);
    printf("X11_GLX_PID=%lu\n", process);
    XMapWindow(display, window);
    XSync(display, False);
    if (!glXMakeCurrent(display, window, context) || protocol_error) fail("glXMakeCurrent");
    const char *vendor = (const char *)glGetString(GL_VENDOR);
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    const char *version = (const char *)glGetString(GL_VERSION);
    if (!vendor || !renderer || !version) fail("glGetString");
    bool direct = glXIsDirect(display, context) != 0;
    int gl_major = 0, gl_minor = 0, profile = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &gl_major);
    glGetIntegerv(GL_MINOR_VERSION, &gl_minor);
    glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile);
    printf("X11_GLX_VENDOR=%s\nX11_GLX_RENDERER=%s\nX11_GLX_GL_VERSION=%s\n", vendor, renderer, version);
    printf("X11_GLX_CONTEXT major=%d minor=%d profile=%d direct=%u software_control=%u\n",
           gl_major, gl_minor, profile, direct, software_control);
    if (virgl_control) printf("X11_GLX_CONTROL=virgl-software-host\n");
    if (glGetError() != GL_NO_ERROR || gl_major < 3 || (gl_major == 3 && gl_minor < 2) ||
        !(profile & GL_CONTEXT_CORE_PROFILE_BIT)) fail("OpenGL-3.2-Core");
    if (!software_control && (!direct || software(renderer) || !dri3 || !present))
        fail("hardware-rendering-required");
    if (virgl_control && (strncmp(renderer, "virgl", 5) || !direct || !dri3 || !present))
        fail("virgl-transport-required");
    unsigned char *pixels = malloc(320U * 240U * 3U);
    if (!pixels) fail("allocate-readback");
    uint64_t previous = 0;
    unsigned verified = 0;
    for (unsigned frame = 1; frame <= 24; ++frame)
    {
        glViewport(0, 0, 320, 240);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.05f, 0.05f, 0.05f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        for (unsigned color = 0; color < 3; ++color)
        {
            glScissor(20 + 100 * color, 20 + (frame * 3) % 70, 80, 100);
            glClearColor(color == 0 ? 1.0f : 0.0f, color == 1 ? 1.0f : 0.0f,
                         color == 2 ? 1.0f : 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glDisable(GL_SCISSOR_TEST);
        if (frame == 1 || frame == 12 || frame == 24)
        {
            glReadBuffer(GL_BACK);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, 320, 240, GL_RGB, GL_UNSIGNED_BYTE, pixels);
            unsigned colors[3] = {0};
            for (size_t i = 0; i < 320U * 240U * 3U; i += 3)
            {
                for (unsigned color = 0; color < 3; ++color)
                    colors[color] += pixels[i + color] > 200 && pixels[i + (color + 1) % 3] < 20 &&
                                     pixels[i + (color + 2) % 3] < 20;
            }
            uint64_t hash = hash_bytes(pixels, 320U * 240U * 3U);
            printf("X11_GLX_SAMPLE frame=%u hash=%016" PRIx64 " red=%u green=%u blue=%u\n",
                   frame, hash, colors[0], colors[1], colors[2]);
            if (hash == previous || colors[0] < 7000 || colors[1] < 7000 || colors[2] < 7000)
                fail("readback-pixels");
            previous = hash;
            ++verified;
        }
        // glFinish covers the current implicit-acquire contract before the
        // server imports the completed buffer. It is not a throughput test.
        glFinish();
        glXSwapBuffers(display, window);
        XSync(display, False);
        if (protocol_error || glGetError() != GL_NO_ERROR) fail("swap");
        printf("X11_GLX_SWAP frame=%u\n", frame);
        // Leave time for an independent observer to capture several visible
        // guest frames. This protocol/pixel probe does not measure frame rate.
        struct timespec delay = {0, 200000000};
        while (nanosleep(&delay, &delay) && errno == EINTR) {}
    }
    free(pixels);
    if (!glXMakeCurrent(display, None, NULL)) fail("unbind-context");
    glXDestroyContext(display, context);
    XDestroyWindow(display, window);
    XFreeColormap(display, colormap);
    XFree(visual);
    XFree(configs);
    XSync(display, False);
    if (protocol_error) fail("destroy");
    XCloseDisplay(display);
    printf("X11_GLX_PASS frames=24 verified=%u direct=%u software_control=%u\n", verified, direct, software_control);
    return 0;
}
