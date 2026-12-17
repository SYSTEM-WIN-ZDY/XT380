#include "../graphics/task_dock_cache.cpp"
#undef malloc
#undef free
#undef memcmp

static unsigned decode_calls;
static bool deny;
static unsigned reads;
static void (*decode_hook)();
static uint8_t file_data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
static Node node{sizeof(file_data), 0};

vfs_node_t vfs_open(const char *) { assert(!spin_depth); return &node; }
bool vfs_check_access(vfs_node_t, const char *, int operation)
{
    assert(!spin_depth && operation == IME_FILE_READ);
    return !deny;
}
size_t vfs_read(vfs_node_t, void *out, size_t, size_t length)
{
    assert(!spin_depth && length <= sizeof(file_data));
    if (deny) return size_t(-1);
    ++reads;
    std::memcpy(out, file_data, length);
    return length;
}
void vfs_close(vfs_node_t) { assert(!spin_depth); }
uint64_t nanoTime() { static uint64_t tick; return ++tick; }
bool decode_task_dock_icon(const uint8_t *encoded, size_t length, SHEET_BUFFER *pixels)
{
    assert(!spin_depth && length == sizeof(file_data));
    ++decode_calls;
    if (decode_hook) { auto hook = decode_hook; decode_hook = nullptr; hook(); }
    for (unsigned i = 0; i < 64 * 64; ++i) pixels[i] = {encoded[0], 2, 3, 255};
    return encoded[0] != 255;
}

static void drain()
{
    for (unsigned i = 0; i < 64 && process_task_dock_icon(); ++i) {}
}

static TaskDockIcon closing, replacement;
static void close_during_decode()
{
    release_task_dock_icon(closing);
    file_data[0] = 19;
    replacement = prepare_task_dock_icon("replacement");
    assert(replacement && replacement != closing);
}

int main()
{
    auto first = prepare_task_dock_icon("first");
    assert(first && !task_dock_icon_pixels(first) && decode_calls == 0);
    auto shared = prepare_task_dock_icon("same authorized bytes at another path");
    assert(shared == first && decode_calls == 0 && reads == 2);
    assert(process_task_dock_icon() && decode_calls == 1);
    assert(task_dock_icon_pixels(first)[0].r == 1);
    release_task_dock_icon(shared);

    // An existing thumbnail never bypasses the current caller's read rights.
    deny = true;
    assert(prepare_task_dock_icon("first") == 0 && reads == 2);
    deny = false;
    // Same path, length and filesystem timestamps, different file contents.
    file_data[0] = 7;
    auto changed = prepare_task_dock_icon("first");
    assert(changed && changed != first);
    drain();
    assert(task_dock_icon_pixels(changed)[0].r == 7);
    assert(task_dock_icon_pixels(first)[0].r == 1);
    release_task_dock_icon(first);
    release_task_dock_icon(changed);

    file_data[0] = 11;
    auto cancelled = prepare_task_dock_icon("closed before decode");
    release_task_dock_icon(cancelled);
    unsigned before = decode_calls;
    drain();
    assert(decode_calls == before);

    file_data[0] = 12;
    closing = prepare_task_dock_icon("closing");
    decode_hook = close_during_decode;
    assert(process_task_dock_icon());
    assert(!task_dock_icon_pixels(replacement));
    drain();
    assert(task_dock_icon_pixels(replacement)[0].r == 19);
    release_task_dock_icon(replacement);

    // Retained paint snapshots survive window close and unrelated evictions.
    file_data[0] = 20;
    auto retained = prepare_task_dock_icon("paint snapshot");
    retain_task_dock_icon(retained);
    drain();
    release_task_dock_icon(retained);
    auto pointer = task_dock_icon_pixels(retained);
    for (unsigned i = 0; i < 80; ++i)
    {
        file_data[0] = (uint8_t)(21 + i);
        auto icon = prepare_task_dock_icon("changing");
        assert(icon);
        drain();
        release_task_dock_icon(icon);
        assert(task_dock_icon_pixels(retained) == pointer && pointer[0].r == 20);
    }
    release_task_dock_icon(retained);

    // A full cache falls back to a placeholder rather than imposing app limits.
    TaskDockIcon pinned[32];
    for (unsigned i = 0; i < 32; ++i)
    {
        file_data[0] = (uint8_t)(120 + i);
        pinned[i] = prepare_task_dock_icon("pinned");
        assert(pinned[i]);
        drain();
    }
    file_data[0] = 200;
    assert(prepare_task_dock_icon("overflow") == 0);
    for (auto icon : pinned) release_task_dock_icon(icon);
    auto available = prepare_task_dock_icon("space available");
    assert(available);
    release_task_dock_icon(available);
    file_data[0] = 255;
    auto malformed = prepare_task_dock_icon("invalid image");
    assert(malformed);
    drain();
    assert(!task_dock_icon_pixels(malformed) && task_dock_icon_stats().failures == 1);
    release_task_dock_icon(malformed);
    node.size = 2 * 1024 * 1024 + 1;
    assert(prepare_task_dock_icon("oversized") == 0);
    node.size = sizeof(file_data);
    const unsigned nonregular[] = {file_dir, file_block, file_stream, file_pipe, file_socket, file_fbdev,
                                   file_keyboard, file_mouse, file_epoll, file_ptmx, file_pts};
    for (unsigned kind : nonregular)
    {
        node.type = kind;
        unsigned previous_reads = reads;
        assert(prepare_task_dock_icon("nonregular") == 0 && reads == previous_reads);
    }
    node.type = 0;
    auto counters = task_dock_icon_stats();
    assert(counters.hits >= 1 && counters.decodes == decode_calls && counters.evictions > 0);
    puts("task dock immutable cache, authorization and lifecycle PASS");
}
