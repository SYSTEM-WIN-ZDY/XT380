#include "../kernel/clipboard.cpp"
#include <atomic>
#include <cerrno>
#include <string>
#include <thread>
#include <vector>
#undef malloc
#undef free

thread_local unsigned        spin_depth;
static UserInfo              user = {10}, outsider = {20};
UserInfo                    *current_user = &user;
static page_directory_t      directory;
static Process               first = {&directory}, second = {&directory};
static thread_local Task     task = {&first, &user};
static std::atomic<uint64_t> clock_ns{100};
static bool                  fail_allocation, fail_user_copy;
tcb_t                        get_current_task()
{
    return &task;
}
uint64_t nanoTime()
{
    return clock_ns.load();
}
void *test_allocate(size_t n)
{
    assert(!spin_depth);
    return fail_allocation ? nullptr : std::malloc(n);
}
void test_free(void *p)
{
    assert(!spin_depth);
    std::free(p);
}
bool test_copy(void *d, const void *s, size_t n)
{
    assert(!spin_depth);
    if (fail_user_copy || (n && (!d || !s))) return false;
    if (n) std::memcpy(d, s, n);
    return true;
}

static uint64_t begin(pcb_t owner = &first, unsigned formats = XCLIP_ALL_FORMATS)
{
    XClipResult id = clipboard_begin_paste(owner, 123, 456, formats);
    assert(id > 0);
    return (uint64_t)id;
}

static std::string text(uint64_t id, pcb_t owner = &first)
{
    XClipInfo info;
    assert(clipboard_info(owner, id, &info) == 0 && info.window == 123 && info.control == 456);
    std::string result((size_t)info.entries[0].bytes, '\0');
    assert(clipboard_read(owner, id, XCLIP_TEXT, result.data(), result.size(), false) == (XClipResult)result.size());
    return result;
}

int main()
{
    static_assert(sizeof(XClipData) == 24 && sizeof(XClipInfo) == 168 && sizeof(XClipOffer) == 208);
    assert(clipboard_begin_paste(&first, 0, 0, 1) == -ENODATA);
    assert(clipboard_set_text("a中😀", 8) > 0);
    uint64_t id = begin();
    assert(clipboard_set_text("new", 3) > 0 && text(id) == "a中😀");
    XClipInfo info;
    assert(clipboard_info(&second, id, &info) == -ESTALE);
    char buffer[16] = "unchanged";
    assert(clipboard_read(&first, id, XCLIP_TEXT, buffer, 1, false) == -ENOSPC);
    assert(std::string(buffer) == "unchanged");
    assert(clipboard_set_text("\xc0\xaf", 2) == -EINVAL);
    fail_allocation = true;
    assert(clipboard_set_text("lost", 4) == -ENOMEM);
    fail_allocation = false;
    uint64_t latest = begin();
    assert(text(latest) == "new");
    assert(clipboard_finish(&first, latest, 0) == 0);
    fail_user_copy = true;
    assert(clipboard_read(&first, id, XCLIP_TEXT, buffer, sizeof(buffer), true) == -EFAULT);
    fail_user_copy = false;
    assert(text(id) == "a中😀");
    assert(clipboard_finish(&first, id, 0) == 0);
    assert(clipboard_finish(&first, id, 0) == -ESTALE);
    assert(clipboard_syscall(XCLIP_PASTE_READ, id, 0x100000001ULL, 0, 0) == -EINVAL);
    assert(clipboard_syscall(XCLIP_PASTE_FINISH, id, 0x100000000ULL, 0, 0) == -EINVAL);
    id = begin();
    clipboard_process_exit(&first);
    assert(clipboard_info(&first, id, &info) == -ESTALE);
    id        = begin(); // Source exit did not erase the copied content.
    clock_ns += 30000000001ULL;
    clipboard_expire();
    assert(clipboard_info(&first, id, &info) == -ESTALE);
    std::vector<uint64_t> tickets;
    for (int i = 0; i < 8; ++i)
        tickets.push_back(begin());
    assert(clipboard_begin_paste(&first, 0, 0, 1) == -EAGAIN);
    clipboard_cancel_window(&first, 123);
    assert(clipboard_begin_paste(&first, 0, 0, XCLIP_FORMAT_BIT(XCLIP_RGBA8)) == -ENODATA);

    struct FilePacket
    {
        XClipFiles header;
        XClipPath  path;
        char       name[7];
    } file = {
        {sizeof(XClipFiles), XCLIP_ABI_VERSION, 1, XCLIP_FILE_MOVE},
        {24, 7},
        "/a.txt"
    };
    XClipOffer offer = {};
    offer.size       = sizeof(offer);
    offer.version    = XCLIP_ABI_VERSION;
    offer.count      = 1;
    offer.entries[0] = {XCLIP_FILES, 0, (XClipU64)&file, sizeof(file)};
    assert(clipboard_publish(offer, false) > 0);
    id     = begin();
    latest = begin(&second);
    assert(clipboard_syscall(XCLIP_CLAIM_MOVE, id, 0, 0, 0) == 0);
    task.parent_group = &second;
    assert(clipboard_syscall(XCLIP_CLAIM_MOVE, latest, 0, 0, 0) == -EBUSY);
    task.parent_group = &first;
    assert(clipboard_set_text("keep", 4) > 0);
    assert(clipboard_finish(&first, id, XCLIP_FINISH_MOVED) == 0);
    clipboard_finish(&second, latest, 0);
    id = begin();
    assert(text(id) == "keep");
    clipboard_finish(&first, id, 0);
    task.user_info = &outsider;
    assert(clipboard_syscall(XCLIP_QUERY, 0, (uint64_t)&info, 0, 0) == -EACCES);
    task.user_info = &user;
    id             = begin();
    clipboard_reset_session();
    assert(clipboard_info(&first, id, &info) == -ESTALE);
    assert(memory_used == 0);

    // Copy/select commands are lifetime-bound even before the first copy.
    id = clipboard_begin_paste(&first, 123, 456, 0);
    assert(id > 0 && clipboard_info(&first, id, &info) == 0 && info.count == 0);
    assert(clipboard_read(&first, id, XCLIP_TEXT, buffer, sizeof(buffer), false) == -ESTALE);
    clipboard_cancel_window(&first, 123);
    assert(clipboard_info(&first, id, &info) == -ESTALE && memory_used == 0);

    struct ImagePacket
    {
        XClipImage header;
        uint32_t   pixel;
    } image = {
        {24, 1, 1, 1, 4, 0},
        0x78563412
    };
    offer.entries[0] = {XCLIP_RGBA8, 0, (XClipU64)&image, sizeof(image)};
    assert(clipboard_publish(offer, false) > 0);
    id = begin(&first, XCLIP_FORMAT_BIT(XCLIP_RGBA8));
    ImagePacket decoded;
    assert(clipboard_read(&first, id, XCLIP_RGBA8, &decoded, sizeof(decoded), false) == sizeof(decoded));
    assert(decoded.pixel == image.pixel);
    image.header.stride = 0xffffffff;
    assert(clipboard_publish(offer, false) == -EINVAL);
    offer.count      = 2;
    offer.entries[1] = offer.entries[0];
    assert(clipboard_publish(offer, false) == -EINVAL);
    clipboard_reset_session();
    assert(memory_used == 0);

    std::vector<std::thread> workers;
    Process                  owners[4] = {{&directory}, {&directory}, {&directory}, {&directory}};
    for (int i = 0; i < 4; ++i)
        workers.emplace_back([&, i] {
            task.parent_group = &owners[i];
            for (int j = 0; j < 200; ++j)
            {
                std::string value = std::to_string(i) + ":" + std::to_string(j);
                assert(clipboard_set_text(value.data(), value.size()) > 0);
                uint64_t    ticket   = begin(&owners[i]);
                std::string captured = text(ticket, &owners[i]);
                assert(captured.find(':') != std::string::npos);
                assert(text(ticket, &owners[i]) == captured);
                clipboard_finish(&owners[i], ticket, 0);
            }
        });
    for (auto &worker : workers)
        worker.join();
    clipboard_reset_session();
    assert(memory_used == 0);
}
