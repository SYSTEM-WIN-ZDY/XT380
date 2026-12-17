// SPDX-License-Identifier: Apache-2.0
// Include before main() in the independent native Wayland protocol harness.

static void *observed_client;
static unsigned observed_callbacks, rejected_callback;

static bool timing_emit(void *context, const void *data, size_t bytes)
{
    uint32_t object, header;
    assert(bytes >= 8);
    memcpy(&object, data, 4);
    memcpy(&header, static_cast<const uint8_t *>(data) + 4, 4);
    if (object == rejected_callback && !(header & 0xffff)) return false;
    return emit(context, data, bytes);
}

void xjwayland::note_frame_callback(void *context, uint32_t surface)
{
    // Other existing harness cases use the same diagnostic build.
    if (context != observed_client) return;
    auto &host = *static_cast<DmabufGpuHost *>(static_cast<Host *>(context));
    assert(surface == 8 && host.captures == 1 && host.presentations == 1);
    assert(event_count(host, 12, 0) == 1);
    assert(event_count(host, 13 + observed_callbacks, 0) == 1);
    ++observed_callbacks;
}

static void frame_hook_cases()
{
    const xjwayland::DmabufBackend gpu = {import_dmabuf, snapshot_after_capture, destroy_dmabuf,
                                         capture_dmabuf, release_dmabuf_capture};
    for (unsigned mode = 0; mode < 5; ++mode)
    {
        DmabufGpuHost host;
        auto callbacks = backend(host);
        callbacks.dmabuf = &gpu;
        callbacks.present = present_dmabuf_capture;
        callbacks.emit = timing_emit;
        auto *session = xjwayland::create(callbacks);
        assert(session && request(session, 1, 1, {2}));
        bind(session, 1, "wl_compositor", 4, 3);
        bind(session, 7, "zwp_linux_dmabuf_v1", 3, 4);
        bind(session, 3, "xdg_wm_base", 1, 5);
        assert(request(session, 3, 0, {8}) && request(session, 5, 2, {9, 8}) && request(session, 9, 1, {10}));
        assert(request(session, 8, 6) && request(session, 9, 4, {configure_serial(host, 9)}));
        assert(request(session, 4, 1, {11}));
        assert(request(session, 11, 1, {0, 0, 64, 0x00ffffff, 0xffffffff}, memory_file()));
        assert(request(session, 11, 3, {12, 16, 16, 0x34325241, 0}));
        assert(request(session, 8, 1, {12, 0, 0}));

        observed_client = callbacks.context;
        observed_callbacks = 0;
        for (unsigned index = 0; index < (mode < 3 ? mode : 2); ++index)
            assert(request(session, 8, 3, {13 + index}));
        // Reject the second done in mode 3; fail publication in mode 4.
        rejected_callback = mode == 3 ? 14 : 0;
        host.fail_present = mode == 4;
        assert(request(session, 8, 6) == (mode < 3));
        assert(host.captures == 1 && host.presentations == 1 && !host.reads);
        assert(observed_callbacks == (mode < 3 ? mode : mode == 3 ? 1 : 0));
        observed_client = nullptr;
        xjwayland::destroy(session);
        assert(!host.live && host.retired_captures == 1 && host.closes == 1);
    }
    puts("Wayland frame hook: zero/one/two queued callbacks, rejected emit and failed publication PASS");
}
