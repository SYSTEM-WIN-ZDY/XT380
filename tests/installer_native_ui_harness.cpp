// SPDX-License-Identifier: Apache-2.0
// Actual production SDK, model and complete UI loop; kernel/window boundaries
// are observable host adapters. Every service/draw call must stay on main TCB.
#include <cassert>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <installer_native.h>

#define main production_ui_main
#include "../user/installer/installer.cpp"
#undef main

static std::thread::id owner_thread;
static unsigned operations[8], draw_calls, closes, powers, sleeps;
static bool permitted = true, session_ready = true, ext4_profile = true;
static int inject_operation, inject_error;
static bool malformed_header, malformed_count, malformed_handle;
static unsigned kernel_state = XJ_INST_NATIVE_JOB_QUEUED;
static unsigned long long kernel_flags;
static unsigned kernel_permille, kernel_stage;
static unsigned long long kernel_done, kernel_total;
static long long kernel_error;
static xj_inst_native_submit last_submit;
static MsgPrcor notify;
static std::string scenario_name;
static std::vector<std::string> visible;

static void check_owner() { assert(std::this_thread::get_id() == owner_thread); }

extern "C" unsigned long long enter_syscall(unsigned long long number, unsigned long long operation,
                                            unsigned long long request_pointer, unsigned long long request_bytes,
                                            unsigned long long output_pointer, unsigned long long output_bytes,
                                            unsigned long long sixth)
{
    check_owner();
    assert(number == XJ_INST_NATIVE_SYSCALL && operation >= 1 && operation <= 7 && !sixth);
    ++operations[operation];
    auto *header = reinterpret_cast<const xj_inst_native_header *>(request_pointer);
    assert(header && header->version == XJ_INST_NATIVE_VERSION && header->bytes == request_bytes &&
           !header->reserved[0] && !header->reserved[1]);
    if (inject_operation == (int)operation) return (unsigned long long)inject_error;
    if (operation != XJ_INST_NATIVE_INFO && operation != XJ_INST_NATIVE_RELEASE_TARGETS &&
        operation != XJ_INST_NATIVE_RELEASE_JOB && !permitted) return (unsigned long long)-13;
    void *output = reinterpret_cast<void *>(output_pointer);
    if (operation == XJ_INST_NATIVE_INFO)
    {
        assert(request_bytes == sizeof(*header) && output_bytes == sizeof(xj_inst_native_info));
        auto *info = static_cast<xj_inst_native_info *>(output);
        xj_inst_native_initialize(info, sizeof(*info));
        info->session_epoch = 17;
        info->package_bytes = 123456;
        info->components = XJ_INST_NATIVE_COMPONENTS_FULL;
        info->language = XJ_INST_NATIVE_LANGUAGE_PACKAGE;
        info->filesystem = ext4_profile ? XJ_INST_NATIVE_FILESYSTEM_EXT4 : 1;
        info->flags = XJ_INST_NATIVE_INFO_SESSION | (session_ready ? XJ_INST_NATIVE_INFO_READY : 0) |
                      (ext4_profile ? XJ_INST_NATIVE_INFO_EXT4 | XJ_INST_NATIVE_INFO_FAT32 : 0);
    }
    else if (operation == XJ_INST_NATIVE_ENUMERATE)
    {
        assert(request_bytes == sizeof(*header) && output_bytes == sizeof(xj_inst_native_targets));
        auto *targets = static_cast<xj_inst_native_targets *>(output);
        xj_inst_native_initialize(targets, sizeof(*targets));
        targets->session_epoch = 17;
        targets->count = malformed_count ? 33 : 2;
        for (unsigned i = 0; i < 2; ++i)
        {
            targets->targets[i].handle = (1ULL << 32) + 10 + i;
            targets->targets[i].bytes = 1ULL << 30;
            targets->targets[i].sector_bytes = 512;
            targets->targets[i].flags = XJ_INST_NATIVE_TARGET_WRITABLE | XJ_INST_NATIVE_TARGET_FLUSH;
            std::snprintf(targets->targets[i].name, sizeof(targets->targets[i].name), "test-target-%u", i);
        }
        if (malformed_handle) targets->targets[0].handle = 0;
    }
    else if (operation == XJ_INST_NATIVE_RELEASE_TARGETS)
    {
        assert(request_bytes == sizeof(xj_inst_native_release_targets) && !output && !output_bytes);
        auto *release = reinterpret_cast<const xj_inst_native_release_targets *>(header);
        assert(!release->reserved && release->count <= 32);
        for (unsigned i = 0; i < release->count; ++i) assert(release->handles[i] >= (1ULL << 32));
    }
    else if (operation == XJ_INST_NATIVE_SUBMIT)
    {
        assert(request_bytes == sizeof(xj_inst_native_submit) && output_bytes == sizeof(xj_inst_native_handle));
        last_submit = *reinterpret_cast<const xj_inst_native_submit *>(header);
        assert(last_submit.session_epoch == 17 && last_submit.target_handle >= (1ULL << 32));
        assert((last_submit.filesystem == XJ_INST_NATIVE_FILESYSTEM_EXT4 ||
                last_submit.filesystem == XJ_INST_NATIVE_FILESYSTEM_FAT32) &&
               last_submit.mode == XJ_INST_NATIVE_MODE_FRESH &&
               last_submit.language == XJ_INST_NATIVE_LANGUAGE_PACKAGE &&
               last_submit.components == XJ_INST_NATIVE_COMPONENTS_FULL && !last_submit.reserved);
        auto *handle = static_cast<xj_inst_native_handle *>(output);
        xj_inst_native_initialize(handle, sizeof(*handle));
        handle->session_epoch = 17;
        handle->handle = malformed_handle ? 0 : (1ULL << 32) + 99;
    }
    else
    {
        assert(request_bytes == sizeof(xj_inst_native_handle));
        auto *handle = reinterpret_cast<const xj_inst_native_handle *>(header);
        assert(handle->session_epoch == 17 && handle->handle == (1ULL << 32) + 99);
        if (operation == XJ_INST_NATIVE_QUERY)
        {
            assert(output_bytes == sizeof(xj_inst_native_job));
            auto *job = static_cast<xj_inst_native_job *>(output);
            xj_inst_native_initialize(job, sizeof(*job));
            job->session_epoch = 17;
            job->handle = handle->handle;
            job->state = kernel_state;
            job->flags = kernel_flags;
            job->error = kernel_error;
            job->progress_stage = kernel_stage;
            job->progress_permille = kernel_permille;
            job->completed_units = kernel_done;
            job->total_units = kernel_total;
            job->package_records = 5;
            job->package_data_bytes = 123456;
        }
        else
        {
            assert(!output && !output_bytes);
            if (operation == XJ_INST_NATIVE_CANCEL)
            {
                if (kernel_state != XJ_INST_NATIVE_JOB_QUEUED) return (unsigned long long)-16;
                kernel_state = XJ_INST_NATIVE_JOB_CANCELLED;
                kernel_error = -4;
            }
        }
    }
    if (malformed_header && output) static_cast<xj_inst_native_header *>(output)->reserved[1] = 1;
    return 0;
}

void xapi_DrawSWText(HDLE, int, int, char *value, UINT32)
{ check_owner(); ++draw_calls; visible.emplace_back(value); }

INT64 xapi_GetTextMetrics(const XTextStyle *style, const char *value, XTextMetrics *output)
{
    check_owner();
    assert(style && output && style->font == XTEXT_FONT_MONO && style->size == 10 &&
           style->unit == XTEXT_SIZE_NATIVE && !style->reserved);
    *output = {};
    output->size = sizeof(*output);
    output->version = XTEXT_VERSION;
    output->ascent = 15;
    output->descent = 5;
    output->line_height = 20;
    output->reference_top = -13;
    output->ch_width = 9;
    for (const unsigned char *p = (const unsigned char *)value; p && *p; ++p)
        if ((*p & 0xc0) != 0x80) output->advance_x += *p < 0x80 ? 9 : 18;
    output->ink_right = output->advance_x;
    output->ink_bottom = value && *value ? 13 : 0;
    return 0;
}

INT64 xapi_DrawTextEx(HDLE handle, INT32 x, INT32 y, const char *value, const XTextStyle *style,
                      UINT32 color, const XTextRect *clip)
{
    check_owner();
    assert(style && style->font == XTEXT_FONT_MONO && style->anchor == XTEXT_ANCHOR_REFERENCE &&
           style->unit == XTEXT_SIZE_NATIVE && !style->reserved);
    assert(clip && clip->width > 0 && clip->height > 0 && x >= clip->x && y >= clip->y);
    xapi_DrawSWText(handle, x, y, const_cast<char *>(value), color);
    return 0;
}

void xapi_DrawMonoTextTop(HDLE handle, INT32 x, INT32 y, char *value, UINT32 color)
{
    xapi_DrawSWText(handle, x, y, value, color);
}

void xapi_DrawRect(HDLE, int, int, int, int, UINT32, bool) { check_owner(); ++draw_calls; }
UINT64 xapi_GetCurrentPermissions(UserPermisson *output)
{ check_owner(); output->mask = permitted ? 127 : 0; return 0; }
UINT64 xapi_LiftPermissions(UserType) { check_owner(); return permitted ? 0 : (UINT64)-13; }
void xapi_RefreshWindow(HDLE) { check_owner(); }
UINT64 xapi_PowerAction(UINT64 action) { check_owner(); assert(action == XPOWER_SHUTDOWN); ++powers; return (UINT64)-5; }
void xapi_CreateWindow(HDLE *output, XWINDOW *) { check_owner(); *output = 1; }
void xapi_GetWindowSize(HDLE, UINT64 *w, UINT64 *h) { check_owner(); *w = 1024; *h = 700; }
void SetMsgPrcor(HDLE, MsgPrcor function) { check_owner(); notify = function; }
void xapi_CloseWindow(HDLE) { check_owner(); ++closes; }

static void send_click(unsigned x, unsigned y, unsigned count = 1)
{
    unsigned calls = operations[XJ_INST_NATIVE_SUBMIT];
    std::thread callback([=] { for (unsigned i = 0; i < count; ++i) notify(MSG_LBUTTON, x, y); });
    callback.join();
    assert(operations[XJ_INST_NATIVE_SUBMIT] == calls);
}

static void send_key(unsigned value)
{
    unsigned calls = operations[XJ_INST_NATIVE_SUBMIT];
    std::thread callback([=] { notify(MSG_KEYDOWN, 0, value); });
    callback.join();
    assert(operations[XJ_INST_NATIVE_SUBMIT] == calls);
}

void xapi_Sleep(UINT64)
{
    check_owner();
    unsigned tick = sleeps++;
    assert(sleeps < 40);
    if (scenario_name == "keyboard")
    {
        if (tick == 0) send_key(XKEY_DOWN);
        if (tick == 1) { send_key('\n'); send_key(XKEY_F8); }
        if (tick == 2)
        {
            // The queued F8 belonged to Home and must not confirm the newly
            // rendered review page. It also cannot invoke a service on callback.
            assert(page == Confirm && !operations[XJ_INST_NATIVE_SUBMIT] && model.selected == 1);
            send_key(XKEY_F2);
        }
        if (tick == 3) send_key(XKEY_F8);
        if (tick == 4)
        {
            assert(operations[XJ_INST_NATIVE_SUBMIT] == 1 && model.has_job());
            assert(last_submit.target_handle == (1ULL << 32) + 11);
            kernel_state = XJ_INST_NATIVE_JOB_RUNNING;
        }
        if (tick == 8) { assert(!model.succeeded()); send_key(XKEY_F12); }
        if (tick == 10)
        {
            assert(!powers);
            kernel_state = XJ_INST_NATIVE_JOB_SUCCEEDED;
            kernel_flags = XJ_INST_NATIVE_JOB_ACTIVATION_DURABLE;
        }
        if (tick == 13) { assert(model.succeeded() && !powers); send_key(XKEY_F12); }
        if (tick == 14) { assert(powers == 1); send_click(970, 40); }
        return;
    }
    if (scenario_name == "unavailable" || scenario_name == "denied")
    {
        assert(!operations[XJ_INST_NATIVE_ENUMERATE] && !operations[XJ_INST_NATIVE_SUBMIT]);
        send_click(970, 40);
        return;
    }
    if (tick == 0) send_click(920, 660, 2); // Same rendered Home: second must not confirm.
    if (tick == 1)
    {
        assert(page == Confirm && !operations[XJ_INST_NATIVE_SUBMIT]);
        send_click(870, 40); // Switch display language on the notification TCB.
    }
    if (tick == 2) send_click(920, 660); // A fresh click on rendered Confirm.
    if (tick == 3)
    {
        assert(operations[XJ_INST_NATIVE_SUBMIT] == 1 && model.has_job());
        kernel_state = XJ_INST_NATIVE_JOB_RUNNING;
    }
    if (tick == 6 && scenario_name == "query-failure")
    {
        inject_operation = XJ_INST_NATIVE_QUERY;
        inject_error = -13;
    }
    if (tick == 7 && scenario_name == "unknown")
    {
        kernel_state = XJ_INST_NATIVE_JOB_QUARANTINED;
        kernel_flags = XJ_INST_NATIVE_JOB_OUTCOME_UNKNOWN | XJ_INST_NATIVE_JOB_ACTIVATION_ATTEMPTED;
        kernel_error = -5;
    }
    if (tick == 7 && scenario_name == "ui")
    {
        kernel_state = XJ_INST_NATIVE_JOB_SUCCEEDED;
        kernel_flags = XJ_INST_NATIVE_JOB_ACTIVATION_DURABLE;
    }
    if (tick == 13 && scenario_name == "ui") send_click(920, 660);
    if (tick == 14)
    {
        if (scenario_name == "ui") assert(model.succeeded() && powers == 1);
        else assert(!powers);
        send_click(970, 40);
    }
}

static void sdk_tests()
{
    xj_inst_native_info info;
    assert(xapi_InstallerNativeInfo(&info) == 0 && info.session_epoch == 17);
    malformed_header = true;
    assert(xapi_InstallerNativeInfo(&info) == -5 && !info.session_epoch && !info.flags);
    malformed_header = false;
    xj_inst_native_targets targets;
    assert(xapi_InstallerNativeEnumerate(&targets) == 0 && targets.count == 2);
    assert(xapi_InstallerNativeReleaseTargets(&targets) == 0);
    malformed_count = true;
    assert(xapi_InstallerNativeEnumerate(&targets) == -5 && !targets.count);
    malformed_count = false;
    malformed_handle = true;
    assert(xapi_InstallerNativeEnumerate(&targets) == -5 && !targets.count);
    malformed_handle = false;
    inject_operation = XJ_INST_NATIVE_ENUMERATE; inject_error = -13;
    assert(xapi_InstallerNativeEnumerate(&targets) == -13 && !targets.count);
    inject_operation = 0;
    assert(xapi_InstallerNativeInfo(nullptr) == -22);
    assert(xapi_InstallerNativeSubmit(nullptr, nullptr) == -22);
    xj_inst_native_handle handle;
    xj_inst_native_initialize(&handle, sizeof(handle));
    assert(xapi_InstallerNativeCancel(&handle) == -22);
}

static installer_ui::NativeModel active_model()
{
    kernel_state = XJ_INST_NATIVE_JOB_QUEUED;
    kernel_flags = 0;
    kernel_error = 0;
    installer_ui::NativeModel state = {};
    state.initialize();
    assert(state.filesystem == XJ_INST_NATIVE_FILESYSTEM_EXT4);
    assert(!state.refresh_info() && state.ready() && !state.enumerate() && state.can_confirm());
    assert(!state.choose_filesystem(XJ_INST_NATIVE_FILESYSTEM_FAT32));
    assert(state.filesystem == XJ_INST_NATIVE_FILESYSTEM_EXT4);
    assert(!state.choose_filesystem(99));
    assert(state.choose_filesystem(XJ_INST_NATIVE_FILESYSTEM_EXT4));
    assert(!state.submit() && state.has_job() && !state.targets.count);
    return state;
}

static void model_tests()
{
    installer_ui::NativeModel state = {};
    state.initialize();
    ext4_profile = false;
    assert(!state.refresh_info() && !state.ready() && state.enumerate() == -19);
    assert(!operations[XJ_INST_NATIVE_ENUMERATE] && !operations[XJ_INST_NATIVE_SUBMIT]);
    ext4_profile = true; session_ready = false;
    assert(!state.refresh_info() && !state.ready() && state.submit() == -19);
    session_ready = true;
    assert(!state.refresh_info() && !state.enumerate());
    inject_operation = XJ_INST_NATIVE_RELEASE_TARGETS; inject_error = -5;
    assert(state.refresh_info() == -5 && state.cleanup_error && !state.can_confirm() && !state.choose(0));
    inject_operation = 0;
    assert(!state.refresh_info() && !state.enumerate());
    inject_operation = XJ_INST_NATIVE_SUBMIT; inject_error = -116;
    assert(state.submit() == -116 && !state.has_job() && state.selected == -1 && !state.targets.count);
    inject_operation = 0;
    state = active_model();
    assert(!state.poll() && state.job.state == XJ_INST_NATIVE_JOB_QUEUED);
    assert(!state.cancel_queued() && state.terminal() && !state.uncertain());
    assert(!state.release_terminal() && !state.has_job());
    state = active_model(); kernel_state = XJ_INST_NATIVE_JOB_RUNNING;
    kernel_permille = 420; kernel_stage = XJ_INST_NATIVE_STAGE_COPYING; kernel_done = 51; kernel_total = 100;
    assert(!state.poll() && state.job.progress_permille == 420 && state.job.completed_units == 51);
    kernel_permille = 1001;
    assert(state.poll() == -5 && state.job.progress_permille == 420 && state.query_failed);
    kernel_permille = 420;
    assert(!state.poll() && !state.query_failed);
    unsigned releases = operations[XJ_INST_NATIVE_RELEASE_JOB], cancels = operations[XJ_INST_NATIVE_CANCEL];
    assert(!state.close() && state.has_job());
    assert(operations[XJ_INST_NATIVE_RELEASE_JOB] == releases && operations[XJ_INST_NATIVE_CANCEL] == cancels);
    inject_operation = XJ_INST_NATIVE_QUERY; inject_error = -13;
    assert(state.poll() == -13 && state.has_job() && state.query_failed);
    inject_operation = 0;
    kernel_state = XJ_INST_NATIVE_JOB_SUCCEEDED; kernel_flags = 0;
    assert(!state.poll() && state.uncertain() && !state.succeeded() && state.release_terminal() == -16);
    kernel_flags = XJ_INST_NATIVE_JOB_ACTIVATION_DURABLE;
    assert(!state.poll() && state.succeeded());
    kernel_flags |= XJ_INST_NATIVE_JOB_OUTCOME_UNKNOWN;
    assert(!state.poll() && state.uncertain() && !state.succeeded());
    kernel_state = XJ_INST_NATIVE_JOB_QUARANTINED;
    assert(!state.poll() && state.close() == 0 && state.has_job());
    // A cleanup error after a successful submit cannot disguise the live job.
    state.initialize(); kernel_state = XJ_INST_NATIVE_JOB_QUEUED; kernel_flags = 0;
    assert(!state.refresh_info() && !state.enumerate());
    inject_operation = XJ_INST_NATIVE_RELEASE_TARGETS; inject_error = -5;
    assert(!state.submit() && state.has_job() && state.cleanup_error == -5);
    inject_operation = 0;
}

static void input_tests()
{
    installer_ui::InputQueue queue;
    for (unsigned i = 0; i < 32; ++i) assert(queue.push({2, i, 0, 1}));
    assert(!queue.push({2, 999, 0, 1}) && queue.take_overflow() && !queue.take_overflow());
    installer_ui::InputEvent event;
    for (unsigned i = 0; i < 32; ++i) assert(queue.pop(&event) && event.first == i);
    assert(!queue.pop(&event));
    std::atomic<unsigned> done{0};
    auto produce = [&](unsigned source)
    {
        for (unsigned i = 0; i < 1000; ++i)
            while (!queue.push({source, i, 0, 1})) std::this_thread::yield();
        ++done;
    };
    std::thread a(produce, 1), b(produce, 2);
    unsigned seen[3] = {}, total = 0;
    while (done != 2 || total != 2000)
        if (queue.pop(&event)) { assert(event.first == seen[event.type]++); ++total; }
    a.join(); b.join();
    assert(seen[1] == 1000 && seen[2] == 1000);
}

int main(int argc, char **argv)
{
    assert(argc == 2); owner_thread = std::this_thread::get_id(); scenario_name = argv[1];
    if (scenario_name == "sdk") sdk_tests();
    else if (scenario_name == "model") model_tests();
    else if (scenario_name == "input") input_tests();
    else
    {
        if (scenario_name == "unavailable") ext4_profile = false;
        if (scenario_name == "denied") permitted = false;
        language = XJ380_LANGUAGE_EN_US;
        assert(run(0, nullptr, nullptr) == 0 && closes == 1 && draw_calls);
        if (scenario_name != "unavailable" && scenario_name != "denied")
            assert(operations[XJ_INST_NATIVE_SUBMIT] == 1);
        if (scenario_name == "query-failure" || scenario_name == "unknown")
        {
            assert(!operations[XJ_INST_NATIVE_RELEASE_JOB] && !operations[XJ_INST_NATIVE_CANCEL]);
            bool warning = false;
            for (const auto &line : visible)
                warning |= line.find("unknown") != std::string::npos || line.find("may still be running") != std::string::npos;
            assert(warning && !powers);
        }
    }
    std::puts("native installer UI scenario passed");
}
