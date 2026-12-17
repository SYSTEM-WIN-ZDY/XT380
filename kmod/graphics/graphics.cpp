#include <graphics/diagnostic_log.h>
#include <graphics/input_timing.h>
#include <graphics/input_trace.h>
#include <ps2/receive_trace.h>
#include <ps2/status_probe.h>
#include <graphics/cadence_policy.h>
#include <graphics/ime.h>
#include <graphics/ime_platform.h>
#include <graphics/animation.h>
#include <graphics/highlight.h>
#include <input_method.h>
#include <graphics/permissions.h>
#include <graphics/clipboard.h>
#include <graphics/window/paint.h>
#if __has_include("../OpenXJ380/kernel/build_settings.h")
#include "../OpenXJ380/kernel/build_settings.h"
#elif __has_include("../../OpenXJ380/kernel/build_settings.h")
#include "../../OpenXJ380/kernel/build_settings.h"
#endif
#include <dlinker.h>
#include <errno.h>
#include <mutex.h>
#include <cpu/longm.h>
#include <efi/fbc.h>
#include <fbdev.h>
#include <fs/vfs/vfs.h>
#include <graphics/GOP.hpp>
#include <graphics/sheet.h>
#include <graphics/window/window.h>
#include <graphics/window_gpu.h>
#include <graphics/window_gpu_abi.h>
#include <xwindow_control.h>
#include <openxj380/config.h>
#include <openxj380/socket.h>
#include <openxj380/syscall.h>
#include <ps2/keyboard.h>
#include <ps2/mouse.h>
#include <pipe.h>
#include <serial_overlay.h>
#include <syscall/pxapi.h>
#include <syscall/syscall.h>
#include <syscall/message_queue.h>
#include <xwindow_control.h>
#include <task/pcb.h>
#include <task/fs_context.h>
#include <task/kernel_worker.h>
#include <ttf.h>
#include <ttf_font.h>
#include <user/dock_settings.h>
#include <user/user.h>
#include <graphics/task_dock.h>
#include <graphics/gpu_host.h>
#include <graphics/gpu_runtime.h>
#include <graphics/perf.h>
#include <xpointer.h>

/* Product-owned state.  The provider never needs to know about these objects. */
bool desktop_done = false;
static bool cadence_desktop_ready;
bool have_full_screen_app = false;
bool allow_to_flush = false;
SHEET_INFO *sht_img = NULL;
XWM_INFO *xwmii = NULL;
SHEET *msid = NULL;
SHEET *mouse_ct_sheet_img = NULL;
SHEET *desktop_ct_sheet = NULL;
SHEET *dock_ct_sheet = NULL;
SHEET *middle_ct_sheet = NULL;
SHEET *mouse_ct_sheet = NULL;
SHEET *top_ct_sheet = NULL;
const FrameBufferConfig *fbc_addr = NULL;
SHEET *zhe_shi_yi_ge_sha_bi_dao_ji_zhi_de_cao_zuo_da_jia_bu_yao_xue___GuoqiFish_is_shabi_and_this_var_is_cao_gao_zhi =
    NULL;

extern mouse_dec ms_dec;
extern SHEET *mouse_ct_sheet_img;
extern bool winRD_lock;
extern "C" void xj380_graphics_keyboard_event(const OpenXJ380KeyboardInterruptInfo *event);
extern "C" void c_keyboard_handler(void *regs_ptr, uint64_t error_code);
extern "C" void c_mouse_handler(void *regs_ptr, uint64_t error_code);
extern "C" void keyboard_usb_key_event(uint8_t usage, uint8_t value, uint8_t pressed);
extern "C" void keyboard_service_global_shortcuts();
extern "C" void keyboard_replay_boot_bytes();

static SHEET_INFO graphics_sheet_info;
static XWM_INFO graphics_window_manager;
static tcb_t graphics_worker_task;
static tcb_t graphics_input_task;
static bool graphics_input_detached;
static bool graphics_forwarding_xj380_keyboard_irq = false;
static bool graphics_forwarding_xj380_mouse_irq = false;

bool graphics_gpu_is_worker()
{
    tcb_t owner = __atomic_load_n(&graphics_worker_task, __ATOMIC_ACQUIRE);
    return owner && owner == get_current_task();
}
// Startup uses the compositor thread. Desktop handoff is one-way and has
// exactly one FIFO consumer, including the worker-creation failure path.
bool graphics_gpu_is_input_worker()
{
    if (!__atomic_load_n(&graphics_input_detached, __ATOMIC_ACQUIRE)) return graphics_gpu_is_worker();
    const tcb_t owner = __atomic_load_n(&graphics_input_task, __ATOMIC_ACQUIRE);
    return owner && owner == get_current_task();
}

// Only callback registration uses this mutex. Input and presentation never wait on it.
static mutex_t message_registration_lock = {SPIN_INIT, MUTEX_UNLOCKED, NULL, NULL, 0, false};

static void graphics_process_exit(void *process)
{
    if (process == NULL) return;
    pcb_t exiting_process = (pcb_t)process;
    ttf_font_process_exit(process);
    mutex_abort_for_process(&message_registration_lock, exiting_process);
    graphics_animation_process_exit(exiting_process);
    window_paint_process_exit(exiting_process);
    abort_image_decode_for_process(exiting_process);
    abort_task_dock_render_for_process(exiting_process);
    abort_toast_for_process(exiting_process);
    abort_window_creation_for_process(exiting_process);
    if (xwmii == NULL || sht_img == NULL) return;
    toast_manager_mark_process_exit(exiting_process);
    delete_process_windows(xwmii, sht_img, exiting_process);
}

static int graphics_process_image(uint32_t operation, void *process, void *other)
{
    if (operation == OPENXJ380_PROCESS_FORK)
        return ttf_font_process_fork(process, other, ((pcb_t)other)->pagedir);
    if (operation == OPENXJ380_PROCESS_EXEC)
        ttf_font_process_exec(process, other);
    if (operation == OPENXJ380_PROCESS_FORK_ABORT)
        ttf_font_process_exec(process, ((pcb_t)process)->pagedir);
    return 0;
}

#if CONFIG_KERNEL_DEBUG_GRAPHICS_SYSCALL_TIMING
// Per-call serial logging serializes every draw syscall and can dominate page startup.
static constexpr uint64_t GRAPHICS_SYSCALL_LOG_THRESHOLD_NS = 1000000ULL;
#endif

void serial_redraw_screen_overlay_part(int x1, int y1, int x2, int y2)
{
    serial_overlay_redraw_part(x1, y1, x2, y2);
}

void serial_redraw_screen_overlay()
{
    serial_overlay_redraw();
}

void serial_show_screen_overlay_now()
{
    // Only this worker renders the overlay; a displayed trusted dialog also
    // suppresses it while its underlying permission request is being retired.
    if (graphics_permissions_active()) return;
    SerialOverlayRect restore{};
    if (serial_overlay_service_visibility(&restore))
    {
        // A GPU-only canvas is newer than the legacy framebuffer pages.
        if (graphics_gpu_restore_composed_scene()) return;
        // The diagnostic overlay only touches GOP, never the backing pages.
        // Restore the active fbdev page, including a fullscreen application's
        // page; otherwise ask the compositor to repaint the covered rectangle.
        if (fbdev_ready())
            fbdev_present_region((uint32_t)restore.x1, (uint32_t)restore.y1,
                                 (uint32_t)restore.x2, (uint32_t)restore.y2);
        else if (sht_img != NULL)
        {
            refresh_part_sheet(sht_img, restore.x1, restore.y1, restore.x2, restore.y2);
            flush_sheet_damage_queue_now(sht_img);
        }
    }
    serial_overlay_show_now();
}

static bool start_window_message_channel(tcb_t owner, const int pipefd[2])
{
    char *cwd = owner ? task_fs_cwd_path(owner) : NULL;
    size_t tid = create_message_thread((void *)(XJ380_PRIVATE_MESSAGE_REVERT_ADDRESS + XPSR_OFFEST),
                                       "Window Message Thread", owner->parent_group, cwd,
                                       (uint64_t)pipefd[0]);
    if ((int64_t)tid >= 0) return true;
    {
        WindowLifetimeGuard lifetime;
        owner->message_pipe_read_fd = owner->message_pipe_write_fd = -1;
    }
    sys_close(pipefd[0], 0, 0, 0, 0, 0, NULL);
    sys_close(pipefd[1], 0, 0, 0, 0, 0, NULL);
    pcb_t process = owner ? owner->parent_group : NULL;
    try_write_serial_fmt(
        "graphics: window message thread create failed error=%lld cwd_missing=%u "
        "proc_status=%u proc_queue=%llu proc_pagedir=%u proc_threads=%u proc_cleanup=%u "
        "owner_status=%u owner_exit=%u\n",
        (long long)(int64_t)tid, cwd == NULL,
        process ? (unsigned int)process->status : 0,
        (unsigned long long)(process ? process->queue_index : size_t(-1)), process && process->pagedir != NULL,
        process && process->thread_queue != NULL,
        process ? (unsigned int)__atomic_load_n(&process->fd_cleanup_state, __ATOMIC_ACQUIRE) : 0,
        owner ? (unsigned int)owner->status : 0,
        owner ? (unsigned int)__atomic_load_n(&owner->kernel_exit_pending, __ATOMIC_ACQUIRE) : 0);
    return false;
}

static bool register_window_message(uint64_t handle, MsgPrcor func, uint64_t flags)
{
    tcb_t caller = get_current_task();
    if (!caller || !xwmii || !handle) return false;
    int pipefd[2] = {-1, -1};
    {
        WindowLifetimeGuard lifetime;
        WINDOWLS *window = xwmii->start;
        while (window && window->ime_user_handle != handle) window = window->next;
        if (!window || !window->w_task || window->w_task->parent_group != caller->parent_group) return false;
        tcb_t owner = window->w_task;
        window->WinMPf = func;
        window->timed_pointer_input = (flags & XAPI_MSG_TIMED_POINTER) != 0;
        if (message_window_channel_valid(owner)) return true;
        owner->message_pipe_read_fd = owner->message_pipe_write_fd = -1;
        if ((int64_t)sys_pipe2(pipefd, O_CLOEXEC, 0, 0, 0, 0, NULL) < 0)
        {
            try_write_serial_fmt("graphics: window message pipe create failed\n");
            return false;
        }
        // Input can already enqueue to this pipe while its reader is being started.
        owner->message_pipe_read_fd = pipefd[0];
        owner->message_pipe_write_fd = pipefd[1];
        // A sibling may register for another thread's window. Its TCB needs
        // the live window pin, while the calling TCB is pinned by this syscall.
        if (owner != caller) return start_window_message_channel(owner, pipefd);
    }
    // No live window pointer escapes. Closing the window during setup is safe:
    // the channel belongs to the caller and is reused by its other windows.
    return start_window_message_channel(caller, pipefd);
}

int do_xapi_SetMsgProc(uint64_t handle, uint64_t func, uint64_t flags)
{
    if (flags & ~XAPI_MSG_TIMED_POINTER) return false;
    if (mutex_lock_recoverable(&message_registration_lock) < 0) return false;
    bool installed = register_window_message(handle, (MsgPrcor)func, flags);
    mutex_unlock(&message_registration_lock);
    return installed;
}

static bool graphics_mouse_event(const OpenXJ380MouseInterruptInfo *event)
{
    if (event == NULL) return false;
    if (graphics_forwarding_xj380_mouse_irq) return true;
    if (event->route == OPENXJ380_INPUT_ROUTE_XJ380_PS2_IRQ)
    {
        graphics_forwarding_xj380_mouse_irq = true;
        c_mouse_handler(event->regs, event->error_code);
        graphics_forwarding_xj380_mouse_irq = false;
        return true;
    }
    if (event->route == OPENXJ380_INPUT_ROUTE_XJ380_USB)
    {
        mouse_inject_report(event->delta_x, event->delta_y, event->buttons, event->wheel);
        return true;
    }
    if (!event->packet_complete) return true;
    mouse_inject_report(event->delta_x, event->delta_y, event->buttons, event->wheel);
    return true;
}

static bool graphics_keyboard_event(const OpenXJ380KeyboardInterruptInfo *event)
{
    if (event == NULL) return false;
    if (graphics_forwarding_xj380_keyboard_irq) return true;
    if (event->route == OPENXJ380_INPUT_ROUTE_XJ380_PS2_IRQ)
    {
        graphics_forwarding_xj380_keyboard_irq = true;
        c_keyboard_handler(event->regs, event->error_code);
        graphics_forwarding_xj380_keyboard_irq = false;
        return true;
    }
    if (event->route == OPENXJ380_INPUT_ROUTE_XJ380_USB)
    {
        keyboard_usb_key_event(event->usb_usage, event->value, event->pressed);
        return true;
    }
    xj380_graphics_keyboard_event(event);
    return true;
}

// Owned by the graphics input consumer; producers never access this timestamp.
static uint64_t graphics_last_input_ns;
// Input-owner copy, sampled only while the window lifetime gate is held.
static bool graphics_input_dragging;
static gpu::InputTiming input_timing;
static gpu::InputTrace input_trace;
static uint64_t cursor_input_ns; // Input owner only; oldest report in the current batch.
static uint64_t scene_pass_max_ns, display_service_max_ns; // Display owner only.

static bool graphics_traced_input_pop(GraphicsRawInput *event)
{
    if (!graphics_input_pop(event)) return false;
    input_trace.dequeued(*event, nanoTime()); // Queue lock has already been released.
    return true;
}

static void graphics_report_input_trace()
{
    ps2_status_service(nanoTime(), cadence_desktop_ready);
    static uint64_t report_sequence;
    static uint64_t last_report_ns;
    const uint64_t now = nanoTime();
    if (now >= last_report_ns && now - last_report_ns < 1000000000ULL) return;
    last_report_ns = now;
    gpu::InputTrace::Sample worst[4]{}, sample{};
    uint64_t pointers = 0, keys = 0, coalesced = 0, canceled = 0, queue_max[2]{};
    uint64_t end_max = 0, invalid = 0;
    const auto duration = [](uint64_t first, uint64_t last) { return first && last >= first ? last - first : 0; };
    // Bound consumer work even if input keeps arriving during the drain.
    for (unsigned i = 0; i < gpu::InputTrace::Capacity && input_trace.pop(&sample); ++i)
    {
        const unsigned kind = sample.kind ? 1 : 0;
        if (!sample.publish_start_ns || sample.dequeue_ns < sample.publish_start_ns ||
            sample.applied_ns < sample.dequeue_ns)
        {
            ++invalid;
            continue;
        }
        const auto queued = duration(sample.publish_start_ns, sample.dequeue_ns);
        if (queued > queue_max[kind]) queue_max[kind] = queued;
        if (!kind) { ++keys; continue; }
        ++pointers;
        if (!sample.service_begin_ns || sample.service_begin_ns < sample.applied_ns ||
            sample.service_end_ns < sample.service_begin_ns)
        {
            ++invalid;
            continue;
        }
        const auto end = duration(sample.capture_ns, sample.service_end_ns);
        if (end > end_max) end_max = end;
        if (sample.canceled) ++canceled;
        else if (sample.sequence != sample.batch_last_sequence) ++coalesced;
        for (auto &saved : worst)
            if (!saved.sequence || duration(sample.capture_ns, sample.service_end_ns) >
                                       duration(saved.capture_ns, saved.service_end_ns))
            {
                const auto old = saved;
                saved = sample;
                sample = old;
                if (!sample.sequence) break;
            }
    }
    ps2_receive_report(now);
    const auto dropped = input_trace.take_dropped();
    if (!pointers && !keys && !dropped && !invalid) return;
    unsigned details = 0;
    for (const auto &row : worst) details += row.sequence != 0;
    const auto report = ++report_sequence;
    graphics_diagnostics_printf("INPUT_TRACE schema=2 report=%llu pointers=%llu keys=%llu coalesced=%llu "
                                "canceled=%llu pointer_queue_max_us=%llu key_queue_max_us=%llu "
                                "capture_to_service_max_us=%llu dropped=%llu invalid=%llu details=%u\n",
                                report, pointers, keys, coalesced, canceled, queue_max[1] / 1000,
                                queue_max[0] / 1000, end_max / 1000, dropped, invalid, details);
    for (const auto &row : worst)
        if (row.sequence)
            graphics_diagnostics_printf("INPUT_POINTER report=%llu seq=%llu batch_last=%llu source=%u capture_ns=%llu "
                                        "publish_start_ns=%llu dequeue_ns=%llu applied_ns=%llu "
                                        "service_begin_ns=%llu service_end_ns=%llu native_begin_ns=%llu "
                                        "native_end_ns=%llu attempted=%u status=%d visible=%u canceled=%u irq_seq=%llu irq_ns=%llu policy=%u epoch=%llu\n",
                                        report, row.sequence, row.batch_last_sequence, unsigned(row.source),
                                        row.capture_ns, row.publish_start_ns, row.dequeue_ns, row.applied_ns,
                                        row.service_begin_ns, row.service_end_ns, row.native.begin_ns, row.native.end_ns,
                                        unsigned(row.native.attempted), int(row.native.status),
                                        unsigned(row.native.visible), unsigned(row.canceled), row.irq_sequence, row.irq_ns, unsigned(row.policy), row.policy_epoch);
}

static void graphics_report_input_timing()
{
    static uint64_t last;
    const uint64_t now = nanoTime();
    if (now >= last && now - last < 1000000000ULL) return;
    last = now;
    graphics_cadence_service(now, cadence_desktop_ready);
    const auto queue = input_timing.take(gpu::InputTiming::Queue);
    const auto gate = input_timing.take(gpu::InputTiming::WindowGate);
    const auto cursor = input_timing.take(gpu::InputTiming::CursorService);
    if (queue.count || cursor.count)
        graphics_diagnostics_printf("INPUT_TIME ns=%llu events=%llu queue_avg_us=%llu queue_max_us=%llu "
                                    "window_gate_max_us=%llu cursor_service_max_us=%llu scene_pass_max_us=%llu "
                                    "display_service_max_us=%llu detached=%u\n",
                                    now, queue.count, queue.count ? queue.total / queue.count / 1000 : 0,
                                    queue.maximum / 1000, gate.maximum / 1000, cursor.maximum / 1000,
                                    scene_pass_max_ns / 1000, display_service_max_ns / 1000,
                                    unsigned(__atomic_load_n(&graphics_input_detached, __ATOMIC_ACQUIRE)));
    scene_pass_max_ns = display_service_max_ns = 0;
}

static void graphics_flush_scene(bool force)
{
    const uint64_t began = nanoTime();
    if (force) flush_sheet_damage_queue_now(sht_img);
    else flush_sheet_damage_queue(sht_img);
    const uint64_t ended = nanoTime();
    if (ended >= began && ended - began > scene_pass_max_ns) scene_pass_max_ns = ended - began;
}


// A focus change can come from the desktop without a mouse report. The
// lifetime gate protects the window list and makes focus precede key edges.
static void graphics_update_wayland_focus(bool reset = false)
{
    if (!xwmii) return;
    const bool modal = graphics_permissions_active();
    WINDOWLS *focused = nullptr;
    for (auto *window = xwmii->start; window; window = window->next)
    {
        if (!window->wayland_input || !window->WinMPf) continue;
        if (!modal && window->w_sheet && window->w_sheet == ms_dec.sht_now) focused = window;
        if (window->wayland_keyboard_focused && (window != focused || reset))
        {
            do_message_unfiltered(MSG_WAYLAND_FOCUS, 0, 0, window->WinMPf, window->w_task);
            window->wayland_keyboard_focused = false;
        }
    }
    if (focused && !focused->wayland_keyboard_focused)
    {
        do_message_unfiltered(MSG_WAYLAND_FOCUS, 1, 0, focused->WinMPf, focused->w_task);
        focused->wayland_keyboard_focused = true;
    }
}

static bool graphics_dispatch_input()
{
    static uint64_t pointer_epoch, pointer_capture, pointer_target;
    graphics_permissions_poll();
    if (!graphics_permissions_active()) keyboard_service_global_shortcuts();
    // Drain legacy duplicate characters; GUI text is synthesized from raw keys.
    get_keyboard_input();
    if (window_lifetime_try_lock())
    {
        graphics_update_wayland_focus();
        window_lifetime_unlock();
    }
    GraphicsRawInput event;
    unsigned handled = 0;
    for (; handled < 64 && graphics_traced_input_pop(&event); ++handled)
    {
        // Hit testing and delivery must refer to the same live window. The
        // outer polls below may wait for services, so they stay outside it.
        const uint64_t gate_began = nanoTime();
        input_timing.record(gpu::InputTiming::Queue, event.queued_ns, gate_began);
        WindowLifetimeGuard input_lifetime;
        input_timing.record(gpu::InputTiming::WindowGate, gate_began, nanoTime());
        if ((event.kind == GraphicsRawInputKind::Mouse || event.kind == GraphicsRawInputKind::AbsoluteMouse) &&
            event.queued_ns && (!cursor_input_ns || event.queued_ns < cursor_input_ns))
            cursor_input_ns = event.queued_ns;
        if (event.kind == GraphicsRawInputKind::Resync || event.kind == GraphicsRawInputKind::MouseResync)
        {
            pointer_epoch = pointer_capture = pointer_target = 0;
            reset_task_dock_pointer();
            const bool reset_keys = event.kind == GraphicsRawInputKind::Resync;
            if (reset_keys) ime_reset_input();
            mouse_apply_input(event);
            graphics_update_wayland_focus(reset_keys);
        }
        else if (event.kind == GraphicsRawInputKind::Mouse || event.kind == GraphicsRawInputKind::AbsoluteMouse)
        {
            int previous_buttons = ms_dec.btn;
            const SHEET *previous_focus = ms_dec.sht_now;
            mouse_apply_input(event);
            if (previous_focus != ms_dec.sht_now) graphics_update_wayland_focus();
            if (previous_buttons != ms_dec.btn)
            {
                pointer_epoch = event.pointer_epoch;
                pointer_capture = event.captured_sheet;
                pointer_target = (uint64_t)ms_dec.sht_now;
            }
        }
        else if (!graphics_permissions_active())
        {
            ImeRawKey key = event.key;
            uint64_t target = (uint64_t)ms_dec.sht_now;
            // A queued click may change focus after this key was captured.
            // Retarget only through that exact earlier pointer transition;
            // unrelated activation/closure still rejects stale window keys.
            if (key.sheet != target && event.pointer_epoch == pointer_epoch &&
                pointer_epoch && key.sheet == pointer_capture && target == pointer_target)
                key.sheet = target;
            graphics_update_wayland_focus();
            WINDOWLS *window = target && xwmii ? sht_found_win(xwmii, sht_img, ms_dec.sht_now) : nullptr;
            if (window && window->wayland_input)
            {
                if (key.sheet == target && window->WinMPf && key.evdev_key &&
                    (key.type == MSG_KEYDOWN || key.type == MSG_KEYUP))
                {
                    if (!graphics_ime_filter_wayland_key(window, key))
                    {
                        const uint64_t message = key.type == MSG_KEYDOWN ? MSG_WAYLAND_KEYDOWN : MSG_WAYLAND_KEYUP;
                        do_message_unfiltered(message, key.evdev_key, key.modifiers, window->WinMPf, window->w_task);
                    }
                }
            }
            else if (key.value) graphics_ime_dispatch_key(key);
        }
        input_trace.applied(event.sequence, nanoTime());
        graphics_input_dragging = ms_dec.win_move_lock || ms_dec.win_resize_lock;
    }
    if (!graphics_permissions_active()) graphics_ime_poll();
    GraphicsInputOverflow overflow = graphics_input_take_overflow();
    if (overflow.motion_dropped || overflow.critical_overflows)
        try_write_serial_fmt("graphics: input pressure motion=%llu resets=%llu\n",
                             (unsigned long long)overflow.motion_dropped,
                             (unsigned long long)overflow.critical_overflows);
    if (handled) __atomic_store_n(&graphics_last_input_ns, nanoTime(), __ATOMIC_RELEASE);
    return handled == 64;
}

static void graphics_worker_poll_wait(bool input_batch_full, bool full_desktop_scene_pending = false)
{
    // A full batch may leave ordered input queued: service it again immediately.
    // Otherwise this permanent service worker is idle. All window/metadata
    // guards and the compositor gate have returned before this poll interval.
    const uint64_t service_began = nanoTime();
    graphics_gpu_service(full_desktop_scene_pending);
    const uint64_t service_ended = nanoTime();
    if (service_ended >= service_began && service_ended - service_began > display_service_max_ns)
        display_service_max_ns = service_ended - service_began;
    if (graphics_gpu_is_worker()) graphics_report_input_timing();
    graphics_perf_service();
    // A 1ms timed sleep can resume much later on the shipped USB kernel.
    // Remain runnable briefly after real input, yielding to other tasks on
    // every pass. Return to the idle sleep after the burst; no busy spin or
    // repeated wake notifications, and no changes to ordered input delivery.
    const uint64_t now = nanoTime();
    const uint64_t last_input = __atomic_load_n(&graphics_last_input_ns, __ATOMIC_ACQUIRE);
    const bool interacting = last_input && now >= last_input && now - last_input < 50000000ULL;
    if (input_batch_full || sheet_cpu_work_pending()) scheduler_yield();
    else if (__atomic_load_n(&graphics_input_detached, __ATOMIC_ACQUIRE) && sheet_gpu_work_pending() &&
             graphics_gpu_virgl_active())
    {
        // The input worker owns motion. While this frame awaits VirGL, give
        // the executor time to run even during the post-input yield burst.
        scheduler_sleep_ns(100000ULL);
    }
    else if (interacting) scheduler_yield();
    else scheduler_sleep_ns(1000000ULL);
}

uint64_t do_xapi_PowerAction(uint64_t action)
{
    return OpenXJ380Socket_PowerAction(action);
}

static void graphics_process_pending_mouse()
{
    const uint64_t cursor_service_began = nanoTime();
    if (ms_dec.need_flush || ms_dec.win_move_pending || ms_dec.win_resize_pending)
    {
        WindowLifetimeGuard lifetime;
        process_mouse_info();
    }
    graphics_gpu_cursor_update();
    // Include the refresh request in this event's cursor-service interval.
    if (!__atomic_load_n(&graphics_input_detached, __ATOMIC_ACQUIRE))
        flush_mouse_cursor_frame_if_due(sht_img);
    const uint64_t cursor_service_ended = nanoTime();
    input_trace.cursor_serviced(cursor_service_began, cursor_service_ended, graphics_gpu_cursor_observation());
    // This is the sole input owner; the display worker must not consume this SPSC ring.
    graphics_report_input_trace();
    if (cursor_input_ns)
    {
        input_timing.record(gpu::InputTiming::CursorService, cursor_input_ns, cursor_service_ended);
        cursor_input_ns = 0;
    }
}

static void graphics_input_worker(void *)
{
    __atomic_store_n(&graphics_input_task, get_current_task(), __ATOMIC_RELEASE);
    while (!__atomic_load_n(&graphics_input_detached, __ATOMIC_ACQUIRE)) scheduler_yield();
    for (;;)
    {
        const bool full = graphics_dispatch_input();
        toast_manager_flush();
        // Dock hit-test/paint state and the permission/IME services retain the
        // same single input owner. Scene snapshots retain the window gate.
        service_task_dock();
        graphics_process_pending_mouse();
        const uint64_t now = nanoTime();
        const uint64_t last = __atomic_load_n(&graphics_last_input_ns, __ATOMIC_ACQUIRE);
        // Ordinary pointer motion has no work left once its queue is drained.
        // Keep the v18 runnable burst for deferred move/resize work, but let an
        // idle pointer consumer sleep as in v13 instead of competing for CPU.
        if (full || (graphics_input_dragging && last && now >= last && now - last < 50000000ULL)) scheduler_yield();
        else scheduler_sleep_ns(1000000ULL);
    }
}

static bool graphics_start_input_worker()
{
    const int64_t tid = int64_t(create_kernel_worker((void *)graphics_input_worker, NULL, "graphics-input"));
    if (tid < 0)
    {
        try_write_serial_fmt("graphics: input worker creation failed=%lld; retaining shared worker\n", tid);
        return false;
    }
    // All startup services and the last main-thread input batch have returned.
    // The new task waits for this publication before touching GUI input state.
    __atomic_store_n(&graphics_input_detached, true, __ATOMIC_RELEASE);
    write_serial_string("graphics: desktop input worker separated from scene composition\n");
    return true;
}

static bool graphics_window_present(const char *path)
{
    WindowLifetimeGuard lifetime;
    return find_window_by_exe_path(xwmii, path) != NULL;
}

static bool graphics_window_lifetime_call(uint64_t number)
{
    // Text calls pin the window inside xapi_draw_text_request and can release it during the device wait.
    switch (number)
    {
    case XAPI_SET_WINDOW_TITLE: case XAPI_CLOSE_WINDOW:
    case XAPI_GET_WIN_SZIE: case XAPI_DRAW_POINT: case XAPI_DRAW_LINE: case XAPI_DRAW_RECT:
    case XAPI_DRAW_RECT_FILL:
    case XAPI_DRAW_SVG: case XAPI_DRAW_FA:
    case XAPI_WRITEBUFFER: case XAPI_WRITEBUFFERA:
    case XAPI_REFRESH_WINDOW: case XAPI_REFRESH_PART_WINDOW:
    case SXAH_SET_TASKBAR_ALPHA: case SXAH_SET_SHORTCUT_BAR_ALPHA:
    case XAPI_BUTTON: case XAPI_BUTTON_EMP: case XAPI_DELETE_BUTTON: case XAPI_PUT_SWITCH:
    case XAPI_SET_SWITCH: case XAPI_DEL_SWITCH: case XAPI_PUT_VERTICAL_SCROLL_BAR:
    case XAPI_PUT_HORIZONTAL_SCROLL_BAR: case XAPI_DELETE_SCROLL_BAR: case XAPI_SET_SCROLL_BAR_POSITION:
    case XAPI_PUT_TEXT_INBOX: case XAPI_GET_TEXT_INBOX: case XAPI_DEL_TEXT_INBOX:
    case XAPI_REG_RB_MENU: case XAPI_URG_RB_MENU:
    case XAPI_DRAW_CHECKBOX: case XAPI_GET_CHECKBOX:
        return true;
    default: return false;
    }
}

static bool graphics_syscall(uint64_t syscall_number, X64_REGS *regs)
{
    if (regs == NULL) return false;
    GraphicsPerfScope performance(GFXPERF_APP_CALL);
#if CONFIG_KERNEL_DEBUG_GRAPHICS_SYSCALL_TIMING
    uint64_t started_ns = nanoTime();
#endif
    // Do not pin a half-initialized window manager while waiting for startup.
    if (syscall_number == XAPI_CREATE_WINDOW)
        while (!winRD_lock) scheduler_yield();
    const bool checkbox_id_call = syscall_number == XAPI_DRAW_CHECKBOX || syscall_number == XAPI_GET_CHECKBOX;
    WindowPaintCall paint_call(syscall_number, checkbox_id_call ? 0 : regs->rdi);
    if (!paint_call.valid) { regs->rax = (uint64_t)-EBADF; return true; }
    // An active surface owns its unpublished pixels until this call releases its reference.
    // Only calls that access a live window need to serialize with input and composition.
    WindowLifetimeGuard lifetime(!paint_call.state && graphics_window_lifetime_call(syscall_number));
    switch (syscall_number)
    {
    case XAPI_WINDOW_CONTROL:
        regs->rax = do_xapi_WindowControl(regs->rdi, regs->rsi, regs->rdx);
        break;
    case XAPI_WINDOW_GPU_IMAGE:
        regs->rax = window_gpu_control(regs->rdi, regs->rsi);
        break;
    case XAPI_WINDOW_PAINT:
        regs->rax = window_paint_control(regs->rdi, regs->rsi, regs->rdx, regs->r10);
        break;
    case XAPI_CLIPBOARD_GUI:
        regs->rax = (uint64_t)graphics_clipboard_syscall(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8);
        break;
    case XAPI_ANIMATION_START:
        regs->rax = (uint64_t)graphics_animation_start_user(regs->rdi, regs->rsi);
        break;
    case XAPI_ANIMATION_CONTROL:
        regs->rax = (uint64_t)graphics_animation_control_user(regs->rdi, regs->rsi);
        break;
    case XAPI_ANIMATION_QUERY:
        regs->rax = (uint64_t)graphics_animation_query_user(regs->rdi, regs->rsi);
        break;
    case XAPI_ANIMATION_RELEASE:
        regs->rax = (uint64_t)graphics_animation_release_user(regs->rdi);
        break;
    case XAPI_IME_SET_CONTEXT: regs->rax = graphics_ime_set_context(regs->rdi); break;
    case XAPI_CREATE_WINDOW: regs->rax = (uint64_t)do_xapi_CreateWindow(regs->rdi, regs->rsi); break;
    case XAPI_SET_WINDOW_TITLE: regs->rax = (uint64_t)do_xapi_SetWindowTitle(regs->rdi, regs->rsi); break;
    case XAPI_CLOSE_WINDOW: regs->rax = (uint64_t)do_xapi_CloseWindow(regs->rdi); break;
    case XAPI_SET_ICON: regs->rax = (uint64_t)do_xapi_SetIcon(regs->rdi, regs->rsi); break;
    case XAPI_GET_WIN_SZIE: regs->rax = (uint64_t)do_xapi_GetWindowSize(regs->rdi, regs->rsi, regs->rdx); break;
    case SXAH_SET_TASKBAR_ALPHA: case SXAH_SET_SHORTCUT_BAR_ALPHA:
    {
        // Only the session Dock can publish the alpha used by its bars.
        WINDOWLS *dock = find_window_by_exe_path(xwmii, "/apps/system/dock/dock.elf");
        tcb_t caller = get_current_task();
        if (!dock || dock->type != XWIN_DOCK || !caller ||
            dock->w_task->parent_group != caller->parent_group)
            regs->rax = (uint64_t)-EACCES;
        else if (regs->rdi > XJ380_DOCK_ALPHA_MAX)
            regs->rax = (uint64_t)-EINVAL;
        else
        {
            const uint8_t alpha = (uint8_t)regs->rdi;
            if (syscall_number == SXAH_SET_TASKBAR_ALPHA) set_task_dock_background_alpha(alpha);
            else toast_set_background_alpha(alpha);
            regs->rax = 0;
        }
        break;
    }
    case XAPI_DRAW_POINT: regs->rax = (uint64_t)do_xapi_DrawPoint(regs->rdi, regs->rsi, regs->rdx, regs->r10); break;
    case XAPI_DRAW_LINE:
        regs->rax = (uint64_t)do_xapi_DrawLine(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_DRAW_RECT:
        regs->rax = (uint64_t)do_xapi_DrawRect(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_DRAW_RECT_FILL:
        regs->rax = (uint64_t)do_xapi_DrawRect_fill(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_TEXT_LAYOUT: regs->rax = (uint64_t)do_xapi_TextLayout(regs->rdi); break;
    case XAPI_DRAW_TEXT:
        regs->rax = (uint64_t)do_xapi_DrawText(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_DRAW_TEXT_L:
        regs->rax = (uint64_t)do_xapi_DrawTextl(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_DRAW_TEXT_SW:
        regs->rax = (uint64_t)do_xapi_DrawSWText(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_DRAW_BMP: do_xapi_DrawBMP(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9); break;
    case XAPI_DRAW_PNG: do_xapi_DrawPNG(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9); break;
    case XAPI_DRAW_PICTURE:
        do_xapi_DrawPicture(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_LOAD_PICTURE: regs->rax = do_xapi_LoadPicture(regs->rdi, regs->rsi, regs->rdx, regs->r10); break;
    case XAPI_DRAW_SVG:
        regs->rax = (uint64_t)xapi_doDrawSvg(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_DRAW_FA:
        regs->rax = (uint64_t)xapi_doDrawFA(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_SET_MSH_PROCOR: regs->rax = (uint64_t)do_xapi_SetMsgProc(regs->rdi, regs->rsi, regs->rdx); break;
    case XAPI_READBUFFER: do_xapi_ReadBuffer(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9); break;
    case XAPI_WRITEBUFFER: do_xapi_WriteBuffer(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9); break;
    case XAPI_READBUFFERA: do_xapi_ReadBufferA(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9); break;
    case XAPI_WRITEBUFFERA:
        do_xapi_WriteBufferA(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_CAPTURE_SCREEN:
        regs->rax = do_xapi_CaptureScreen(regs->rdi, regs->rsi, regs->rdx, regs->r10);
        break;
    case XAPI_REFRESH_WINDOW: regs->rax = (uint64_t)do_xapi_RefreshWindow(regs->rdi); break;
    case XAPI_BUTTON: do_xapi_Button(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8); break;
    case XAPI_BUTTON_EMP: do_xapi_ButtonEmp(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8); break;
    case XAPI_DELETE_BUTTON: do_xapi_DeleteButton(regs->rdi, regs->rsi); break;
    case XAPI_PUT_SWITCH: do_xapi_PutSwitch(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8); break;
    case XAPI_SET_SWITCH: do_xapi_SetSwitch(regs->rdi, regs->rsi, regs->rdx); break;
    case XAPI_DEL_SWITCH: do_xapi_DeleteSwitch(regs->rdi, regs->rsi); break;
    case XAPI_DRAW_CHECKBOX: do_xapi_DrawCheckbox(regs->rdi); break;
    case XAPI_GET_CHECKBOX: regs->rax = (uint64_t)do_xapi_GetCheckbox(regs->rdi); break;
    case XAPI_PUT_VERTICAL_SCROLL_BAR:
        do_xapi_PutVerticalScrollBar(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_PUT_HORIZONTAL_SCROLL_BAR:
        do_xapi_PutHorizontalScrollBar(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9);
        break;
    case XAPI_DELETE_SCROLL_BAR: do_xapi_DeleteScrollBar(regs->rdi, regs->rsi); break;
    case XAPI_SET_SCROLL_BAR_POSITION: do_xapi_SetScrollBarPosition(regs->rdi, regs->rsi, regs->rdx); break;
    case XAPI_PUT_TEXT_INBOX:
        regs->rax = do_xapi_PutTextInputBox(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8);
        break;
    case XAPI_GET_TEXT_INBOX: regs->rax = do_xapi_GetTextInputBox(regs->rdi, regs->rsi); break;
    case XAPI_DEL_TEXT_INBOX: regs->rax = do_xapi_DeleteTextInputBox(regs->rdi); break;
    case XAPI_REG_RB_MENU: do_xapi_RegisterRightButtonMenu(regs->rdi, regs->rsi, regs->rdx); break;
    case XAPI_URG_RB_MENU: do_xapi_DeleteRightButtonMenu(regs->rdi); break;
    case XAPI_REFRESH_PART_WINDOW:
        regs->rax = (uint64_t)do_xapi_RefreshPartWindow(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8);
        break;
    case XAPI_GET_PIC_SIZE: GetPictureSize((int *)regs->rdi, (int *)regs->rsi, (char *)regs->rdx); break;
    case XAPI_CALC_TEXT_WIDTH: regs->rax = calc_ttf_length((char *)regs->rdi, regs->rsi); break;
    case XAPI_POWER_ACTION: regs->rax = do_xapi_PowerAction(regs->rdi); break;
    case XAPI_BROKEN: do_xapi_Broken((char *)regs->rdi); break;
    case XAPI_SEND_APP_MSG: regs->rax = do_xapi_SendAppMessage((char *)regs->rdi, (char *)regs->rsi); break;
    case XAPI_NOTIFY_SEND: regs->rax = do_xapi_SendNotification((const XApiNotificationRequest *)regs->rdi); break;
    case XAPI_NOTIFY_SET_PROCOR: regs->rax = do_xapi_SetNotifyPrcor(regs->rdi); break;
    case SXAH_SET_INPUT_SETTINGS:
        regs->rax = keyboard_set_settings(regs->rdi, regs->rsi, regs->rdx, regs->r10) ? 0 : (uint64_t)-EIO;
        mouse_set_settings(regs->r8, regs->r9);
        break;
    default:
        // Other syscall providers may handle this request; it is not a failed draw.
        performance.cancel();
        return false;
    }
#if CONFIG_KERNEL_DEBUG_GRAPHICS_SYSCALL_TIMING
    uint64_t elapsed_ns = nanoTime() - started_ns;
    if (elapsed_ns >= GRAPHICS_SYSCALL_LOG_THRESHOLD_NS)
    {
        try_write_serial_fmt("graphics syscall %llu: %lluus\n", syscall_number, elapsed_ns / 1000ULL);
    }
#endif
    performance.finish();
    return true;
}

static int (*installer_boot_launch)();
static unsigned char installer_graphics_tag;

static void graphics_worker(void *argument)
{
    __atomic_store_n(&graphics_worker_task, get_current_task(), __ATOMIC_RELEASE);
    write_serial_string("graphics module: input-worker-20261123 rev=1\n");
    const bool installer_boot = argument == &installer_graphics_tag;
    const FrameBufferConfig *fbc = fbc_addr;
    if (fbc == NULL) return;
    fbdev_setup(*fbc);
    graphics_perf_initialize(fbc->horizontal_resolution, fbc->vertical_resolution);
    graphics_gpu_initialize(*fbc);
    init_sheet(*fbc, &graphics_sheet_info);
    sht_img = &graphics_sheet_info;
    init_xwm(&graphics_window_manager);
    xwmii = &graphics_window_manager;

    // 0 桌面层
    create_sheet(sht_img, 0, 0, fbc->horizontal_resolution, fbc->vertical_resolution, FixedSheetType, 0,
                 &desktop_ct_sheet);
    // 1-32699 窗口层
    // 32700 任务栏/快捷栏层
    create_sheet(sht_img, 0, 0, fbc->horizontal_resolution, fbc->vertical_resolution, FixedSheetType, 32700,
                 &dock_ct_sheet);
    // 32701-32758 预留
    // 32759 预留层（登录等不能覆盖鼠标的系统画面）
    create_sheet(sht_img, 0, 0, fbc->horizontal_resolution, fbc->vertical_resolution, FixedSheetType, 32759,
                 &middle_ct_sheet);
    // 32760-32765 预留
    // 32766 鼠标层
    create_sheet(sht_img, (fbc->horizontal_resolution - 16) / 2, (fbc->vertical_resolution - 57) / 2, 29, 22,
                 FixedSheetType, 32766,
                 &mouse_ct_sheet);
    // 32767 最顶层（预留）
    create_sheet(sht_img, 0, 0, fbc->horizontal_resolution, fbc->vertical_resolution, FixedSheetType, 32767,
                 &top_ct_sheet);
    mouse_ct_sheet_img = mouse_ct_sheet;
    msid = mouse_ct_sheet;
    if (desktop_ct_sheet == NULL || dock_ct_sheet == NULL || middle_ct_sheet == NULL || mouse_ct_sheet == NULL ||
        top_ct_sheet == NULL)
        return;

    init_ttf();
    graphics_ime_initialize();
    graphics_permissions_initialize();
    graphics_highlight_initialize();
    draw_mouse(sht_img, mouse_ct_sheet);
    allow_to_flush = true;
    winRD_lock = true;
    refresh_sheet(sht_img);
    graphics_flush_scene(true);
    serial_redraw_screen_overlay();
    desktop_done = true;

    user_session_use_root();
    init_xuls();
    task_dock_service_init();
    if (installer_boot)
    {
        // The normal credential launcher gives an explicit bootstrap Admin
        // process before a login session exists. No synthetic Root user is
        // created, and the native service still checks that original process.
        int result = installer_boot_launch ? installer_boot_launch() : -ENODEV;
        try_write_serial_fmt("graphics: installer launch result=%d\n", result);
        while (true)
        {
            bool input_batch_full = graphics_dispatch_input();
            toast_manager_flush();
            service_task_dock();
            graphics_process_pending_mouse();
            graphics_flush_scene(false);
            serial_show_screen_overlay_now();
            graphics_worker_poll_wait(input_batch_full);
        }
    }
    create_user_process_from_file((char *)"/apps/system/login/login.elf", NULL, NULL);
    while (!user_session_is_ready() || current_user == NULL || current_user->user_type == XUT_Root)
    {
        bool input_batch_full = graphics_dispatch_input();
        service_task_dock();
        graphics_process_pending_mouse();
        graphics_flush_scene(true);
        serial_show_screen_overlay_now();
        graphics_worker_poll_wait(input_batch_full);
    }
    ime_enable();
    ime_service();
    // Desktop session roots carry the login principal to their descendants.
    const char *desktop_path = "/apps/system/desktop/desktop.elf";
    int desktop_pid = create_authenticated_session_process(desktop_path);
    try_write_serial_fmt("graphics: desktop launch pid=%d\n", desktop_pid);

    constexpr uint64_t DESKTOP_START_TIMEOUT_NS = 5000000000ULL;
    uint64_t desktop_deadline = nanoTime() + DESKTOP_START_TIMEOUT_NS;
    while (!graphics_window_present(desktop_path) && nanoTime() < desktop_deadline)
    {
        bool input_batch_full = graphics_dispatch_input();
        service_task_dock();
        graphics_process_pending_mouse();
        graphics_flush_scene(true);
        serial_show_screen_overlay_now();
        graphics_worker_poll_wait(input_batch_full);
    }
    if (!graphics_window_present(desktop_path)) try_write_serial_fmt("graphics: desktop window startup timed out\n");

    const char *dock_path = "/apps/system/dock/dock.elf";
    int dock_pid = -1;
    constexpr int DOCK_START_ATTEMPTS = 3;
    constexpr uint64_t DOCK_START_TIMEOUT_NS = 2000000000ULL;
    for (int attempt = 1; attempt <= DOCK_START_ATTEMPTS; ++attempt)
    {
        dock_pid = create_authenticated_session_process(dock_path);
        try_write_serial_fmt("graphics: dock launch attempt=%d pid=%d\n", attempt, dock_pid);
        uint64_t dock_deadline = nanoTime() + DOCK_START_TIMEOUT_NS;
        while (!graphics_window_present(dock_path) && nanoTime() < dock_deadline)
        {
            bool input_batch_full = graphics_dispatch_input();
            service_task_dock();
            graphics_process_pending_mouse();
            graphics_flush_scene(true);
            serial_show_screen_overlay_now();
            graphics_worker_poll_wait(input_batch_full);
        }
        if (graphics_window_present(dock_path)) break;
        try_write_serial_fmt("graphics: dock window startup timed out attempt=%d\n", attempt);
    }

    const bool separate_input = graphics_start_input_worker();
    cadence_desktop_ready = true;
    while (true)
    {
        bool input_batch_full = false;
        if (!separate_input)
        {
            input_batch_full = graphics_dispatch_input();
            toast_manager_flush();
            service_task_dock();
            graphics_process_pending_mouse();
        }
        // Software-pointer fallback remains with the sole compositor owner.
        // The input worker only publishes its damage and updates the native plane.
        if (separate_input) flush_mouse_cursor_frame_if_due(sht_img);
        graphics_flush_scene(false);
        serial_show_screen_overlay_now();
        graphics_worker_poll_wait(input_batch_full, sheet_full_scene_pending());
    }
}

extern "C" int mbedtls_sha256(const unsigned char *data, size_t bytes, unsigned char *digest, int sha224);

static const GpuHostServices graphics_gpu_host = {
    GpuHostServices::abi_version,
    sizeof(GpuHostServices),
    g2d_surface_wrap,
    g2d_surface_describe,
    g2d_execute,
    g2d_fill_rect,
    g2d_register_driver3,
    g2d_register_display,
    g2d_register_image_capture,
    gfx_render_register,
    graphics_perf_begin,
    graphics_perf_end,
    graphics_cadence_policy_requested,
    graphics_cadence_policy_latched,
    graphics_cadence_callback_record,
    graphics_diagnostics_vprintf,
    mbedtls_sha256,
};

static int graphics_start(void *argument)
{
    graphics_input_set_clock(nanoTime);
    const FrameBufferConfig *fbc = (const FrameBufferConfig *)OpenXJ380Socket_FramebufferConfig();
    if (fbc == NULL) return -1;
    if (const int error = xj380_gpu_bind_host(&graphics_gpu_host)) return error;
    fbc_addr = fbc;

    if (OpenXJ380Socket_RegisterMouseHook(graphics_mouse_event) != 0) return -1;
    if (OpenXJ380Socket_RegisterKeyboardHook(graphics_keyboard_event) != 0)
    {
        OpenXJ380Socket_UnregisterMouseHook(graphics_mouse_event);
        return -1;
    }
    if (OpenXJ380Socket_RegisterSyscallHook(graphics_syscall) != 0)
    {
        OpenXJ380Socket_UnregisterKeyboardHook(graphics_keyboard_event);
        OpenXJ380Socket_UnregisterMouseHook(graphics_mouse_event);
        return -1;
    }
    if (OpenXJ380Socket_RegisterProcessExitHook(graphics_process_exit) != 0)
    {
        OpenXJ380Socket_UnregisterSyscallHook(graphics_syscall);
        OpenXJ380Socket_UnregisterKeyboardHook(graphics_keyboard_event);
        OpenXJ380Socket_UnregisterMouseHook(graphics_mouse_event);
        return -1;
    }

    if (OpenXJ380Socket_RegisterProcessImageHook(graphics_process_image) != 0)
    {
        OpenXJ380Socket_UnregisterProcessExitHook(graphics_process_exit);
        OpenXJ380Socket_UnregisterSyscallHook(graphics_syscall);
        OpenXJ380Socket_UnregisterKeyboardHook(graphics_keyboard_event);
        OpenXJ380Socket_UnregisterMouseHook(graphics_mouse_event);
        return -1;
    }

    if (xj380_ime_install_platform() != 0)
    {
        OpenXJ380Socket_UnregisterProcessImageHook(graphics_process_image);
        OpenXJ380Socket_UnregisterProcessExitHook(graphics_process_exit);
        OpenXJ380Socket_UnregisterSyscallHook(graphics_syscall);
        OpenXJ380Socket_UnregisterKeyboardHook(graphics_keyboard_event);
        OpenXJ380Socket_UnregisterMouseHook(graphics_mouse_event);
        return -1;
    }

    /* dlmain runs before interrupts and the scheduler are enabled.  Initialize
     * the product input path here so the i8042 setup has the same ordering as
     * the original built-in XJ380 implementation. */
    keyboard_init();
    mouse_init();
    keyboard_replay_boot_bytes();
    size_t tid = create_kernel_worker((void *)graphics_worker, argument, "graphics");
    if ((int64_t)tid < 0)
    {
        OpenXJ380Socket_UnregisterProcessImageHook(graphics_process_image);
        OpenXJ380Socket_UnregisterProcessExitHook(graphics_process_exit);
        OpenXJ380Socket_UnregisterSyscallHook(graphics_syscall);
        OpenXJ380Socket_UnregisterKeyboardHook(graphics_keyboard_event);
        OpenXJ380Socket_UnregisterMouseHook(graphics_mouse_event);
        return (int)tid;
    }
    return 0;
}

extern "C" __attribute__((used)) __attribute__((visibility("default"))) int dlmain(void)
{
    return graphics_start(NULL);
}

// Product installer module entry; it shares the normal compositor/input
// initialization while keeping normal login/desktop startup unchanged.
extern "C" __attribute__((used, visibility("default"))) int xj380_graphics_start_installer(int (*launch)())
{
    if (!launch || installer_boot_launch) return -EINVAL;
    installer_boot_launch = launch;
    int error = graphics_start(&installer_graphics_tag);
    if (error) installer_boot_launch = NULL;
    return error;
}
