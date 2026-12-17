#include <cassert>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <graphics/animation.h>
#include <graphics/animation_notification.h>

unsigned test_spin_depth;
static unsigned lifetime_depth, sheet_depth, generations, notification_attempts;
static uint64_t now_ns = 1000000000ULL;
static bool notification_available = true, channel_available = true, acknowledge_in_delivery;
static bool fail_copy_to;
static page_directory_t directory;
static TestProcess process = {1, &directory}, other_process = {2, &directory};
static TestTask task = {&process}, other_task = {&other_process};
static tcb_t current_task = &task;
static SHEET sheet = {100, 200, 80, 60, true}, other_sheet = {400, 300, 40, 30, true};
static SHEET_INFO sheet_info = {1920, 1080};
SHEET_INFO *sht_img = &sheet_info;
static WINDOWLS window = {&sheet, &task, nullptr, XWIN_NORMAL, 101, false, true};
static WINDOWLS other_window = {&other_sheet, &other_task, nullptr, XWIN_NORMAL, 202, false, true};
static XWM_INFO window_info = {&window};
XWM_INFO *xwmii = &window_info;

struct Rectangle { int left, top, right, bottom; };
struct Notification { XAnimHandle handle; uint64_t tag; };
struct UserRegion { uintptr_t address; size_t size; bool readable, writable; };
static std::vector<Rectangle> damage;
static std::vector<Notification> notifications;
static std::vector<UserRegion> user_regions;

uint64_t nanoTime()
{
    return now_ns;
}

tcb_t get_current_task()
{
    return current_task;
}

void window_lifetime_lock()
{
    assert(test_spin_depth == 0 && lifetime_depth == 0);
    ++lifetime_depth;
}

void window_lifetime_unlock()
{
    assert(test_spin_depth == 0 && lifetime_depth == 1);
    --lifetime_depth;
}

void lock_sheet_manager()
{
    assert(lifetime_depth == 1 && sheet_depth == 0);
    ++sheet_depth;
    ++test_spin_depth;
}

void unlock_sheet_manager()
{
    assert(sheet_depth == 1 && test_spin_depth);
    --test_spin_depth;
    --sheet_depth;
}

bool sheet_contains(SHEET_INFO *info, SHEET *target)
{
    assert(info == sht_img && sheet_depth == 1 && target);
    return target->live;
}

void sheet_manager_note_mutation()
{
    assert(sheet_depth == 1);
    ++generations;
}

void refresh_part_sheet(SHEET_INFO *info, int left, int top, int right, int bottom)
{
    assert(info == sht_img && test_spin_depth == 0 && sheet_depth == 0);
    assert(left >= 0 && top >= 0 && right <= (int)info->scrx && bottom <= (int)info->scry);
    assert(left < right && top < bottom);
    damage.push_back({left, top, right, bottom});
}

bool animation_notification_channel(WINDOWLS *target, uint64_t *channel)
{
    assert(test_spin_depth == 0 && lifetime_depth == 1);
    if (!channel_available || !target->has_callback) return false;
    *channel = target->ime_user_handle + 1000;
    return true;
}

bool animation_try_notify(WINDOWLS *target, uint64_t handle, uint64_t tag, uint64_t channel)
{
    assert(test_spin_depth == 0 && lifetime_depth == 1);
    ++notification_attempts;
    if (!notification_available || !channel_available || channel != target->ime_user_handle + 1000) return false;
    notifications.push_back({handle, tag});
    if (acknowledge_in_delivery)
    {
        XAnimSnapshot snapshot = {};
        assert(graphics_animation_query(target->w_task->parent_group, handle, &snapshot) == 0);
        graphics_animation_acknowledge(target->w_task->parent_group, handle, snapshot.sequence);
    }
    return true;
}

static bool has_region(const void *address, size_t bytes, bool writing)
{
    uintptr_t start = (uintptr_t)address;
    for (const UserRegion &region : user_regions)
    {
        if (start < region.address || bytes > region.size || start - region.address > region.size - bytes) continue;
        return writing ? region.writable : region.readable;
    }
    return false;
}

bool copy_from_user_pagedir(page_directory_t *pagedir, void *output, const void *input, size_t bytes)
{
    assert(test_spin_depth == 0 && pagedir == &directory);
    if (!has_region(input, bytes, false)) return false;
    memcpy(output, input, bytes);
    return true;
}

bool copy_to_user_pagedir(page_directory_t *pagedir, void *output, const void *input, size_t bytes)
{
    assert(test_spin_depth == 0 && pagedir == &directory);
    if (fail_copy_to || !has_region(output, bytes, true)) return false;
    memcpy(output, input, bytes);
    return true;
}

bool user_range_mapped(page_directory_t *pagedir, const void *address, size_t bytes)
{
    assert(test_spin_depth == 0 && pagedir == &directory);
    return has_region(address, bytes, false) || has_region(address, bytes, true);
}

static XAnimDesc description(unsigned target = XANIM_TARGET_WINDOW_POSITION)
{
    XAnimDesc result = {};
    result.size = sizeof(result);
    result.version = XANIM_ABI_VERSION;
    result.target = target;
    result.window = window.ime_user_handle;
    result.duration_ms = 1000;
    result.value_count = target == XANIM_TARGET_WINDOW_POSITION ? 2 : 1;
    result.from[0] = 100;
    result.from[1] = target == XANIM_TARGET_WINDOW_POSITION ? 200 : 0;
    result.to[0] = 300;
    result.to[1] = target == XANIM_TARGET_WINDOW_POSITION ? 400 : 0;
    return result;
}

static XAnimResult try_start(const XAnimDesc &desc, XAnimHandle *handle, pcb_t owner = &process,
                             WINDOWLS *target = &window)
{
    window_lifetime_lock();
    XAnimResult result = graphics_animation_start(owner, target, desc, handle);
    window_lifetime_unlock();
    return result;
}

static XAnimHandle start(const XAnimDesc &desc, pcb_t owner = &process, WINDOWLS *target = &window)
{
    XAnimHandle handle = 0;
    assert(try_start(desc, &handle, owner, target) == 0 && handle);
    return handle;
}

static XAnimSnapshot query(XAnimHandle handle, pcb_t owner = &process)
{
    XAnimSnapshot result = {};
    window_lifetime_lock();
    assert(graphics_animation_query(owner, handle, &result) == 0);
    window_lifetime_unlock();
    assert(result.size == sizeof(result) && result.version == XANIM_ABI_VERSION && result.handle == handle);
    return result;
}

static XAnimResult control(XAnimHandle handle, unsigned operation, pcb_t owner = &process)
{
    window_lifetime_lock();
    XAnimResult result = graphics_animation_control(owner, handle, operation);
    window_lifetime_unlock();
    return result;
}

static XAnimResult release(XAnimHandle handle, pcb_t owner = &process)
{
    window_lifetime_lock();
    XAnimResult result = graphics_animation_release(owner, handle);
    window_lifetime_unlock();
    return result;
}

static void tick(unsigned elapsed_ms = 0)
{
    now_ns += (uint64_t)elapsed_ms * 1000000;
    graphics_animation_tick(now_ns);
    assert(test_spin_depth == 0 && lifetime_depth == 0 && sheet_depth == 0);
}

static void expect_position(int x, int y)
{
    assert(sheet.bx == x && sheet.by == y);
}

static void position_scenario()
{
    XAnimHandle linear = start(description());
    assert(query(linear).state == XANIM_PENDING);
    tick();
    assert(query(linear).state == XANIM_RUNNING && generations == 0 && damage.empty());
    tick(500);
    expect_position(200, 300);
    assert(generations == 1 && damage.size() == 2);
    assert(damage[0].left == 100 && damage[0].top == 200 && damage[0].right == 180 && damage[0].bottom == 260);
    assert(damage[1].left == 200 && damage[1].top == 300);
    XAnimSnapshot middle = query(linear);
    assert(middle.progress == XANIM_PROGRESS_ONE / 2 && middle.elapsed_ms == 500);
    tick(5000);
    expect_position(300, 400);
    assert(query(linear).state == XANIM_COMPLETED && query(linear).progress == XANIM_PROGRESS_ONE);
    unsigned complete_generations = generations;
    sheet.bx = 123;
    sheet.by = 456;
    tick(100);
    expect_position(123, 456);
    assert(generations == complete_generations);
    assert(release(linear) == 0);

    XAnimDesc cubic = description();
    cubic.flags = XANIM_FROM_CURRENT;
    cubic.curve.id = XANIM_EASE_OUT_CUBIC;
    cubic.to[0] = 323;
    cubic.to[1] = 656;
    XAnimHandle eased = start(cubic);
    // FROM_CURRENT is captured at the first frame, not at syscall publication.
    sheet.bx = 100;
    sheet.by = 200;
    tick(100);
    expect_position(100, 200);
    tick(500);
    expect_position(295, 599);
    assert(query(eased).progress == XANIM_PROGRESS_ONE / 2);
    tick(500);
    expect_position(323, 656);
    assert(release(eased) == 0);

    XAnimDesc clipped = description();
    clipped.duration_ms = 0;
    clipped.to[0] = -40;
    clipped.to[1] = -30;
    start(clipped);
    damage.clear();
    tick(100);
    expect_position(-40, -30);
    assert(damage.size() == 2);
    assert(damage[1].left == 0 && damage[1].top == 0 && damage[1].right == 40 && damage[1].bottom == 30);
}

static void controls_scenario()
{
    XAnimDesc desc = description(XANIM_TARGET_VALUE);
    desc.value_count = 4;
    for (unsigned i = 0; i < 4; ++i) { desc.from[i] = (int)i * -100; desc.to[i] = 100 - (int)i * 100; }
    XAnimHandle handle = start(desc);
    tick();
    tick(200);
    XAnimSnapshot sample = query(handle);
    assert(sample.values[0] == 20 && sample.values[1] == -80 && sample.values[2] == -180 && sample.values[3] == -280);
    now_ns += 100000000;
    assert(control(handle, XANIM_PAUSE) == 0);
    tick(100);
    sample = query(handle);
    assert(sample.state == XANIM_PAUSED && sample.values[0] == 30 && sample.elapsed_ms == 300);
    tick(100);
    assert(query(handle).values[0] == 30);
    assert(control(handle, XANIM_RESUME) == 0);
    tick(200);
    assert(query(handle).state == XANIM_RUNNING && query(handle).values[0] == 50);
    assert(control(handle, XANIM_CANCEL) == 0);
    assert(query(handle).state == XANIM_CANCELLED);
    assert(control(handle, XANIM_FINISH) == 0 && control(handle, XANIM_RESUME) == 0);
    tick(1000);
    assert(query(handle).state == XANIM_CANCELLED && query(handle).values[0] == 50);

    XAnimDesc delayed = description();
    delayed.delay_ms = 500;
    delayed.from[0] = -20;
    XAnimHandle waiting = start(delayed);
    tick(100);
    tick(100);
    assert(control(waiting, XANIM_PAUSE) == 0);
    tick(100);
    expect_position(100, 200);
    assert(query(waiting).state == XANIM_PAUSED && query(waiting).elapsed_ms == 0);
    assert(control(waiting, XANIM_FINISH) == 0);
    tick(100);
    expect_position(300, 400);
    assert(query(waiting).state == XANIM_COMPLETED);
    assert(control(waiting, XANIM_CANCEL) == 0);
    assert(query(waiting).state == XANIM_COMPLETED);

    XAnimDesc instant = description();
    instant.duration_ms = 0;
    instant.delay_ms = 500;
    instant.to[0] = 500;
    XAnimHandle immediate = start(instant);
    tick(100);
    tick(400);
    expect_position(300, 400);
    assert(query(immediate).state == XANIM_PENDING);
    tick(100);
    expect_position(500, 400);
    assert(query(immediate).state == XANIM_COMPLETED);
    assert(control(immediate, 0) == -EINVAL);

    XAnimHandle finished_before_start = start(description(XANIM_TARGET_VALUE));
    assert(control(finished_before_start, XANIM_FINISH) == 0);
    tick(100);
    assert(query(finished_before_start).state == XANIM_COMPLETED && query(finished_before_start).values[0] == 300);
}

static void replacement_scenario()
{
    XAnimHandle filler = start(description(XANIM_TARGET_VALUE));
    XAnimDesc desc = description();
    desc.flags = XANIM_FROM_CURRENT;
    XAnimHandle older = start(desc);
    tick();
    tick(200);
    expect_position(140, 240);
    assert(release(filler) == 0);
    desc.to[0] = 800;
    desc.to[1] = 900;
    XAnimHandle newer = start(desc); // Reuses an earlier slot than the old animation.
    tick(100);
    expect_position(160, 260);
    assert(query(older).state == XANIM_CANCELLED && query(newer).state == XANIM_RUNNING);
    tick(500);
    expect_position(480, 580);
    assert(release(older) == 0);
    desc.to[0] = 1000;
    desc.to[1] = 1000;
    XAnimHandle latest = start(desc);
    tick(100);
    assert(query(newer).state == XANIM_CANCELLED);
    assert(query(latest).values[0] == sheet.bx && query(latest).values[1] == sheet.by);
    tick(1000);
    expect_position(1000, 1000);

    assert(release(newer) == 0 && release(latest) == 0);
    desc.flags = 0;
    desc.from[0] = 0;
    desc.from[1] = 0;
    XAnimHandle unstarted = start(desc);
    desc.from[0] = 500;
    desc.from[1] = 500;
    XAnimHandle winner = start(desc);
    tick(100);
    expect_position(500, 500);
    assert(query(unstarted).state == XANIM_CANCELLED && query(winner).state == XANIM_RUNNING);
}

static void lifetime_scenario()
{
    window.next = &other_window;
    XAnimDesc desc = description();
    XAnimHandle handle = start(desc);
    tick();
    assert(control(handle, XANIM_CANCEL, &other_process) == -ENOENT);
    assert(release(handle, &other_process) == -ENOENT);
    XAnimSnapshot result = {};
    window_lifetime_lock();
    assert(graphics_animation_query(&other_process, handle, &result) == -ENOENT);
    graphics_animation_forget_window(&window);
    window_lifetime_unlock();
    assert(query(handle).state == XANIM_CANCELLED);
    // Simulate allocator reuse: stale animations must not touch the new window.
    window.w_sheet = reinterpret_cast<SHEET *>(uintptr_t(1));
    tick(200);
    window.w_sheet = &sheet;
    sheet.bx = 700;
    sheet.by = 700;
    tick(100);
    expect_position(700, 700);
    assert(release(handle) == 0 && release(handle) == -ENOENT);
    XAnimHandle next = start(desc);
    assert(next != handle);
    assert(control(handle, XANIM_FINISH) == -ENOENT);
    tick(100);
    graphics_animation_cancel_position(&sheet);
    tick(200);
    expect_position(100, 200);
    assert(query(next).state == XANIM_CANCELLED);
    XAnimHandle other = start(description(XANIM_TARGET_VALUE), &other_process, &other_window);
    graphics_animation_process_exit(&process);
    window_lifetime_lock();
    assert(graphics_animation_query(&process, next, &result) == -ENOENT);
    window_lifetime_unlock();
    assert(query(other, &other_process).state == XANIM_PENDING);
    graphics_animation_process_exit(&other_process);
}

static void capacity_scenario()
{
    XAnimDesc desc = description(XANIM_TARGET_VALUE);
    std::vector<XAnimHandle> handles;
    for (unsigned i = 0; i < 256; ++i) handles.push_back(start(desc));
    XAnimHandle rejected = 0;
    assert(try_start(desc, &rejected) == -ENOSPC && rejected == 0);
    assert(window.w_task == &task && window.w_sheet == &sheet);
    assert(release(handles[13]) == 0);
    XAnimHandle replacement = start(desc);
    assert(replacement > handles.back());
    graphics_animation_process_exit(&process);
    for (unsigned i = 0; i < 256; ++i) start(desc);
    graphics_animation_process_exit(&process);
}

static void notifications_scenario()
{
    XAnimDesc desc = description(XANIM_TARGET_VALUE);
    desc.flags = XANIM_NOTIFY;
    desc.tag = 0xfedcba9876543210ULL;
    XAnimHandle handle = start(desc);
    notification_available = false;
    tick();
    assert(notification_attempts == 1 && notifications.empty());
    tick(100);
    assert(notification_attempts == 2);
    notification_available = true;
    tick(100);
    assert(notifications.size() == 1 && notifications[0].handle == handle && notifications[0].tag == desc.tag);
    XAnimSnapshot first = query(handle);
    tick(100);
    assert(notifications.size() == 1); // Outstanding update coalesces later frames.
    graphics_animation_acknowledge(&process, handle, first.sequence);
    tick(100);
    assert(notifications.size() == 2);
    graphics_animation_acknowledge(&process, handle, first.sequence); // A stale acknowledgement cannot consume this.
    tick(100);
    assert(notifications.size() == 2);
    graphics_animation_acknowledge(&process, handle, query(handle).sequence);
    tick(600);
    assert(query(handle).state == XANIM_COMPLETED && notifications.size() == 3);
    graphics_animation_acknowledge(&process, handle, query(handle).sequence);
    tick(100);
    assert(notifications.size() == 3);
    assert(release(handle) == 0);

    // A very fast application can query while delivery is outside the state
    // lock; the manager must not recreate an outstanding acknowledgement.
    acknowledge_in_delivery = true;
    XAnimHandle fast = start(desc);
    tick(100);
    tick(100);
    assert(notifications.size() == 5 && query(fast).state == XANIM_RUNNING);
}

static void user_boundary_scenario()
{
    window.next = &other_window;
    XAnimDesc desc = description(XANIM_TARGET_VALUE);
    desc.flags = XANIM_NOTIFY;
    XAnimHandle output = 0;
    XAnimSnapshot result = {};
    result.size = sizeof(result);
    result.version = XANIM_ABI_VERSION;
    user_regions = {
        {(uintptr_t)&desc, sizeof(desc), true, false},
        {(uintptr_t)&output, sizeof(output), true, true},
        {(uintptr_t)&result, sizeof(result), true, true},
    };
    assert(graphics_animation_start_user(1, (uintptr_t)&output) == -EFAULT);
    assert(graphics_animation_start_user((uintptr_t)&desc, 1) == -EFAULT);
    desc.window = ~0ULL;
    assert(graphics_animation_start_user((uintptr_t)&desc, (uintptr_t)&output) == -ENOENT);
    desc.window = other_window.ime_user_handle;
    assert(graphics_animation_start_user((uintptr_t)&desc, (uintptr_t)&output) == -EPERM);
    desc.window = window.ime_user_handle;
    fail_copy_to = true;
    assert(graphics_animation_start_user((uintptr_t)&desc, (uintptr_t)&output) == -EFAULT && output == 0);
    tick();
    assert(notifications.empty());
    fail_copy_to = false;
    assert(graphics_animation_start_user((uintptr_t)&desc, (uintptr_t)&output) == 0 && output != 0);
    tick(100);
    assert(notifications.size() == 1);
    fail_copy_to = true;
    assert(graphics_animation_query_user(output, (uintptr_t)&result) == -EFAULT);
    tick(100);
    assert(notifications.size() == 1); // Failed copy did not acknowledge the outstanding notice.
    fail_copy_to = false;
    result.size = 1;
    assert(graphics_animation_query_user(output, (uintptr_t)&result) == -EINVAL);
    result.size = sizeof(result);
    result.version = 99;
    assert(graphics_animation_query_user(output, (uintptr_t)&result) == -EINVAL);
    result.version = XANIM_ABI_VERSION;
    assert(graphics_animation_query_user(output, 1) == -EFAULT);
    assert(graphics_animation_query_user(output, (uintptr_t)&result) == 0 && result.handle == output);
    tick(100);
    assert(notifications.size() == 2);
    assert(graphics_animation_control_user(output, 0x100000001ULL) == -EINVAL);
    current_task = nullptr;
    assert(graphics_animation_start_user((uintptr_t)&desc, (uintptr_t)&output) == -ESRCH);
    assert(graphics_animation_control_user(output, XANIM_CANCEL) == -ESRCH);
    assert(graphics_animation_query_user(output, (uintptr_t)&result) == -ESRCH);
    assert(graphics_animation_release_user(output) == -ESRCH);
    current_task = &other_task;
    assert(graphics_animation_release_user(output) == -ENOENT);
    current_task = &task;
    assert(graphics_animation_release_user(output) == 0);
    assert(graphics_animation_query_user(output, (uintptr_t)&result) == -ENOENT);
}

static void validation_scenario()
{
    XAnimHandle output = 0;
    const XAnimDesc original = description();
    std::vector<XAnimDesc> invalid;
    XAnimDesc desc = original; desc.size--; invalid.push_back(desc);
    desc = original; desc.version++; invalid.push_back(desc);
    desc = original; desc.target = 99; invalid.push_back(desc);
    desc = original; desc.flags = 4; invalid.push_back(desc);
    desc = original; desc.value_count = 0; invalid.push_back(desc);
    desc = original; desc.value_count = 3; invalid.push_back(desc);
    desc = original; desc.reserved = 1; invalid.push_back(desc);
    desc = original; desc.reserved64[1] = 1; invalid.push_back(desc);
    desc = original; desc.from[2] = 1; invalid.push_back(desc);
    desc = original; desc.to[3] = 1; invalid.push_back(desc);
    desc = original; desc.curve.id = 99; invalid.push_back(desc);
    desc = original; desc.curve.reserved = 1; invalid.push_back(desc);
    desc = original; desc.curve.params[3] = 1; invalid.push_back(desc);
    desc = original; desc.duration_ms = XANIM_MAX_TIME_MS + 1; invalid.push_back(desc);
    desc = original; desc.delay_ms = XANIM_MAX_TIME_MS + 1; invalid.push_back(desc);
    desc = description(XANIM_TARGET_VALUE); desc.flags = XANIM_FROM_CURRENT; invalid.push_back(desc);
    desc = description(XANIM_TARGET_VALUE); desc.value_count = 5; invalid.push_back(desc);
    for (const XAnimDesc &bad : invalid) assert(try_start(bad, &output) == -EINVAL && output == 0);
    assert(try_start(original, &output, &other_process) == -EPERM);
    window.is_maximized = true;
    assert(try_start(original, &output) == -EBUSY);
    window.is_maximized = false;
    window.type = XWIN_DESKTOP;
    assert(try_start(original, &output) == -EINVAL);
    window.type = XWIN_NORMAL;
    desc = original;
    desc.to[0] = INT_MAX;
    assert(try_start(desc, &output) == -ERANGE);
    desc = original;
    desc.flags = XANIM_NOTIFY;
    window.has_callback = false;
    assert(try_start(desc, &output) == -EINVAL);
    window.has_callback = true;
    desc = original;
    desc.duration_ms = desc.delay_ms = XANIM_MAX_TIME_MS;
    assert(try_start(desc, &output) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::string scenario = argv[1];
    if (scenario == "position") position_scenario();
    else if (scenario == "controls") controls_scenario();
    else if (scenario == "replacement") replacement_scenario();
    else if (scenario == "lifetime") lifetime_scenario();
    else if (scenario == "capacity") capacity_scenario();
    else if (scenario == "notifications") notifications_scenario();
    else if (scenario == "user_boundary") user_boundary_scenario();
    else if (scenario == "validation") validation_scenario();
    else assert(false);
    assert(test_spin_depth == 0 && sheet_depth == 0 && lifetime_depth == 0);
    std::printf("animation manager: %s passed\n", argv[1]);
}
