#include <xtext_layout.h>
// SPDX-License-Identifier: Apache-2.0
// Original native installer UI. Window callbacks only enqueue input; the main
// user TCB owns all versioned service requests and opaque handles.
#include <krlibc.h>
#include <x3api.h>
#include <xj380_i18n.h>
#include <installer_native.h>
#include "native_events.h"
#include "native_model.h"
#include "partition_model.h"

namespace
{
constexpr UINT32 background = 0x0B3D91FF;
constexpr UINT32 panel = 0xF7FBFFFF;
constexpr UINT32 border = 0x9CC7F4FF;
constexpr UINT32 text = 0x102A43FF;
constexpr UINT32 muted = 0x526A83FF;
constexpr UINT32 white = 0xFFFFFFFF;
constexpr UINT32 blue = 0x136FDCFF;
constexpr UINT32 gray = 0x94A3B8FF;
constexpr UINT32 red = 0xD64545FF;
constexpr UINT32 green = 0x1EAD63FF;

enum Page { Home, Confirm, Progress };
HDLE window_handle;
UINT64 width = 1024, height = 700;
int language = XJ380_LANGUAGE_ZH_CN;
Page page = Home;
unsigned first_row;
bool dirty = true, leave_requested;
unsigned long long display_frame;
installer_ui::InputQueue inputs;
installer_ui::NativeModel model;
installer_ui::PartitionModel partitions;
char partition_size[24];
bool partition_size_selected = false;
char notice[192];
unsigned poll_ticks;


bool inside(UINT64 x, UINT64 y, int left, int top, int right, int bottom)
{
    return left >= 0 && top >= 0 && x >= (UINT64)left && y >= (UINT64)top &&
           x <= (UINT64)right && y <= (UINT64)bottom;
}

void label(int x, int y, const char *value, UINT32 color = text)
{
    xapi_DrawMonoTextTop(window_handle, x, y, (char *)value, color);
}

void rect(int left, int top, int right, int bottom, UINT32 color)
{
    xapi_DrawRect(window_handle, left, top, right, bottom, color, true);
}

void button(int left, int top, int right, int bottom, const char *value, bool enabled = true)
{
    rect(left, top, right, bottom, enabled ? blue : gray);
    const XTextMetrics metrics = xtext_metrics(XTEXT_FONT_MONO, 10, value);
    const int label_width = metrics.ink_right - metrics.ink_left;
    const int x = left + (right - left + 1 - label_width) / 2;
    const XTextStyle style = xtext_style(XTEXT_FONT_MONO, 10, XTEXT_ANCHOR_REFERENCE);
    const XTextRect clip = {left, top, right - left + 1, bottom - top + 1};
    xapi_DrawTextEx(window_handle, x, xtext_reference_y(top, clip.height, XTEXT_FONT_MONO, 10),
                   value, &style, white, &clip);
}

void set_notice(const char *value)
{
    snprintf(notice, sizeof(notice), "%s", value);
    dirty = true;
}

bool authorize()
{
    UserPermisson permissions = {};
    unsigned required = user_type_permission_mask(XUT_Admin);
    if (xapi_GetCurrentPermissions(&permissions) == 0 &&
        (user_permission_mask(permissions) & required) == required) return true;
    if (xapi_LiftPermissions(XUT_Admin) == 0) return true;
    set_notice(xapi_Translate(language, "installer.admin_access_was_denied_no_install_was_submitted", NULL));
    return false;
}

void bytes_text(xj_inst_native_u64 bytes, char *output, unsigned capacity)
{
    const xj_inst_native_u64 gib = 1024ULL * 1024 * 1024;
    if (bytes >= gib)
        snprintf(output, capacity, "%llu.%llu GiB", (unsigned long long)(bytes / gib),
                 (unsigned long long)((bytes % gib) * 10 / gib));
    else snprintf(output, capacity, "%llu MiB", (unsigned long long)(bytes / (1024 * 1024)));
}

bool small_window() { return width < 640 || height < 480; }
int left_width() { return (int)width * 55 / 100 - 32; }
unsigned visible_rows()
{
    unsigned rows = height > 330 ? (unsigned)(height - 330) / 52 : 1;
    return rows > 8 ? 8 : rows ? rows : 1;
}

void refresh_targets()
{
    if (model.has_job()) return;
    first_row = 0;
    notice[0] = 0;
    partitions.count = 0;
    partitions.selected = partitions.esp = -1;
    if (model.refresh_info() < 0) { dirty = true; return; }
    if (!model.ready()) { dirty = true; return; }
    if (!authorize()) return;
    if (!model.enumerate()) partitions.refresh(model);
    dirty = true;
}

void header(const char *subtitle)
{
    rect(0, 0, (int)width - 1, (int)height - 1, background);
    rect(0, 0, (int)width - 1, 92, 0x0F5FB8FF);
    label(24, 20, xapi_Translate(language, "installer.xj380_installer", NULL), white);
    label(24, 56, subtitle, 0xE7F3FFFF);
    button((int)width - 292, 20, (int)width - 202, 60, "中文");
    button((int)width - 192, 20, (int)width - 102, 60, "English");
    button((int)width - 92, 20, (int)width - 16, 60, xapi_Translate(language, "installer.close", NULL));
}

void footer()
{
    if (notice[0]) label(24, (int)height - 94, notice, 0xFFE3ADFF);
    else if (page == Home)
        label(24, (int)height - 94, xapi_Translate(language, "installer.arrows_select_enter_review_f2_language_f5_refresh", NULL), white);
    else if (page == Confirm)
        label(24, (int)height - 94, partitions.enabled ?
            (language == XJ380_LANGUAGE_ZH_CN ? "Esc 返回；F8 确认所选分区的操作" : "Esc: back; F8: apply the selected partition operation") :
            xapi_Translate(language, "installer.esc_back_f8_erase_the_selected_disk_and_install", NULL), white);
    else if (model.succeeded() && partitions.enabled && partitions.action)
        label(24, (int)height - 94, language == XJ380_LANGUAGE_ZH_CN ?
              "返回分区列表后可继续操作或安装。" : "Return to the partition list to continue.", white);
    else if (model.succeeded())
        label(24, (int)height - 94, xapi_Translate(language, "installer.f12_shut_down", NULL), white);
    if (model.error)
    {
        char value[96];
        snprintf(value, sizeof(value), "%s %lld", xapi_Translate(language, "installer.service_status", NULL), (long long)model.error);
        label(24, (int)height - 120, value, 0xFFE3ADFF);
    }
}

void unavailable()
{
    if (!model.have_info)
    {
        label(44, 158, xapi_Translate(language, "installer.no_native_installer_session_is_available", NULL), red);
        label(44, 198, xapi_Translate(language, "installer.no_legacy_installation_write_path_was_invoked", NULL), muted);
    }
    else if (model.info.filesystem != XJ_INST_NATIVE_FILESYSTEM_EXT4 ||
             !(model.info.flags & XJ_INST_NATIVE_INFO_EXT4))
    {
        label(44, 158, xapi_Translate(language, "installer.this_media_does_not_support_native_ext4_installation", NULL), red);
        label(44, 198, xapi_Translate(language, "installer.use_ext4_installation_media", NULL), muted);
    }
    else
    {
        label(44, 158, xapi_Translate(language, "installer.boot_validation_or_the_installation_profile_is_not_ready_writes_a", NULL), red);
    }
}

void draw_home()
{
    header(xapi_Translate(language, "installer.fresh_installation_choose_the_target_disk", NULL));
    rect(24, 112, (int)width - 24, (int)height - 142, panel);
    if (!model.ready()) unavailable();
    else
    {
        int left = left_width();
        label(40, 128, xapi_Translate(language, "installer.choose_the_target_disk_to_erase", NULL));
        unsigned rows = visible_rows();
        for (unsigned row = 0; row < rows && first_row + row < model.targets.count; ++row)
        {
            unsigned index = first_row + row;
            const auto &target = model.targets.targets[index];
            int y = 164 + (int)row * 52;
            rect(40, y, left, y + 44, model.selected == (int)index ? 0xD7EAFFFF : 0xEDF4FBFF);
            char capacity[48], value[160];
            bytes_text(target.bytes, capacity, sizeof(capacity));
            snprintf(value, sizeof(value), "%s  %s", target.name, capacity);
            label(50, y + 12, value);
        }
        if (!model.targets.count)
            label(44, 176, xapi_Translate(language, "installer.no_eligible_installation_target_was_found", NULL), muted);
        int x = left + 24;
        label(x, 132, xapi_Translate(language, "installer.fresh_install_of_the_complete_package", NULL), blue);
        label(x, 180, xapi_Translate(language, "installer.system_filesystem_ext4", NULL));
        label(x, 230, xapi_Translate(language, "installer.uefi_boot_partition_fat32", NULL));
        if (height >= 600)
        {
            label(x, 290, xapi_Translate(language, "installer.keep_the_package_s_target_language", NULL));
            label(x, 330, xapi_Translate(language, "installer.fresh_install_existing_users_and_files_are_erased", NULL), muted);
            label(x, 370, xapi_Translate(language, "installer.capacity_and_disk_state_are_rechecked_at_start", NULL), muted);
        }
        int controls = (int)height - 194;
        button(40, controls, 124, controls + 36, xapi_Translate(language, "installer.prev", NULL), first_row != 0);
        button(136, controls, 220, controls + 36, xapi_Translate(language, "installer.next", NULL), first_row + rows < model.targets.count);
        char count[80];
        snprintf(count, sizeof(count), "%u %s", model.targets.count, xapi_Translate(language, "installer.eligible_targets", NULL));
        label(238, controls + 8, count, muted);
    }
    button(24, (int)height - 60, 174, (int)height - 20, xapi_Translate(language, "installer.refresh_targets", NULL));
    button((int)width - 210, (int)height - 60, (int)width - 24, (int)height - 20,
           xapi_Translate(language, "installer.review_enter", NULL), model.can_confirm());
    footer();
}

void draw_confirm()
{
    header(xapi_Translate(language, "installer.verify_the_target_confirmation_erases_the_entire_disk", NULL));
    rect(24, 112, (int)width - 24, (int)height - 142, panel);
    if (model.can_confirm())
    {
        const auto &target = model.targets.targets[model.selected];
        char capacity[48], value[192];
        bytes_text(target.bytes, capacity, sizeof(capacity));
        snprintf(value, sizeof(value), "%s: %s  %s", xapi_Translate(language, "installer.target", NULL), target.name, capacity);
        label(44, 148, value, blue);
        label(44, 202, xapi_Translate(language, "installer.all_partitions_and_existing_data_on_this_target_will_be_removed", NULL), red);
        snprintf(value, sizeof(value), "%s: %s   /   %s: FAT32",
                 xapi_Translate(language, "installer.system_partition", NULL),
                 "ext4",
                 xapi_Translate(language, "installer.boot_partition", NULL));
        label(44, 254, value);
        label(44, 300, xapi_Translate(language, "installer.install_the_complete_package_and_keep_its_target_language_setting", NULL));
        if (height >= 600)
            label(44, 346, xapi_Translate(language, "installer.fresh_installation_erases_existing_users", NULL), muted);
    }
    button(24, (int)height - 60, 174, (int)height - 20, xapi_Translate(language, "installer.back", NULL));
    button((int)width - 262, (int)height - 60, (int)width - 24, (int)height - 20,
           xapi_Translate(language, "installer.erase_and_install_f8", NULL), model.can_confirm());
    footer();
}

const char *progress_stage_text(unsigned stage)
{
    switch (stage)
    {
        case XJ_INST_NATIVE_STAGE_PREFLIGHT: return xapi_Translate(language, "installer.checking_target_and_packages", NULL);
        case XJ_INST_NATIVE_STAGE_PARTITIONING: return xapi_Translate(language, "installer.building_and_verifying_the_partition_table", NULL);
        case XJ_INST_NATIVE_STAGE_FORMATTING: return xapi_Translate(language, "installer.formatting_the_system_partition", NULL);
        case XJ_INST_NATIVE_STAGE_DIRECTORIES: return xapi_Translate(language, "installer.creating_system_directories", NULL);
        case XJ_INST_NATIVE_STAGE_COPYING: return xapi_Translate(language, "installer.writing_system_files", NULL);
        case XJ_INST_NATIVE_STAGE_LINKS: return xapi_Translate(language, "installer.creating_file_links", NULL);
        case XJ_INST_NATIVE_STAGE_METADATA: return xapi_Translate(language, "installer.writing_file_attributes", NULL);
        case XJ_INST_NATIVE_STAGE_BUILDING_ESP: return xapi_Translate(language, "installer.building_the_boot_partition", NULL);
        case XJ_INST_NATIVE_STAGE_VERIFYING_ROOT: return xapi_Translate(language, "installer.verifying_the_complete_system_partition", NULL);
        case XJ_INST_NATIVE_STAGE_VERIFYING_ESP: return xapi_Translate(language, "installer.verifying_the_boot_partition", NULL);
        case XJ_INST_NATIVE_STAGE_ACTIVATING: return xapi_Translate(language, "installer.syncing_and_publishing_boot_configuration", NULL);
        case XJ_INST_NATIVE_STAGE_COMPLETE: return xapi_Translate(language, "installer.installation_complete", NULL);
        default: return xapi_Translate(language, "installer.waiting_for_the_installation_job", NULL);
    }
}

void draw_progress()
{
    header(xapi_Translate(language, "installer.closing_this_ui_does_not_cancel_a_submitted_kernel_job", NULL));
    rect(24, 112, (int)width - 24, (int)height - 142, panel);
    const char *title = xapi_Translate(language, "installer.request_submitted_waiting_for_job_status", NULL);
    UINT32 color = blue;
    if (model.query_failed)
    {
        title = xapi_Translate(language, "installer.status_is_unavailable_the_job_may_still_be_running_keep_power_on", NULL);
        color = red;
    }
    else if (model.have_job && (model.job.flags & XJ_INST_NATIVE_JOB_BOOT_ENTRY_FAILED))
    {
        title = language == XJ380_LANGUAGE_ZH_CN ? "系统文件已验证，但 UEFI 启动项注册失败。" :
            "System files verified; UEFI boot-entry registration failed.";
        color = red;
    }
    else if (model.uncertain())
    {
        title = xapi_Translate(language, "installer.the_write_outcome_is_unknown_or_quarantined_do_not_retry_automati", NULL);
        color = red;
    }
    else if (model.succeeded())
    {
        title = partitions.enabled && partitions.action ?
            (language == XJ380_LANGUAGE_ZH_CN ? "分区操作已完成。" : "Partition operation completed.") :
            xapi_Translate(language, "installer.installation_completed_and_passed_durable_verification", NULL);
        color = green;
    }
    else if (model.have_job)
    {
        if (model.job.state == XJ_INST_NATIVE_JOB_QUEUED)
            title = xapi_Translate(language, "installer.job_queued_the_target_will_be_revalidated_before_writes", NULL);
        else if (model.job.state == XJ_INST_NATIVE_JOB_RUNNING)
            title = xapi_Translate(language, "installer.building_and_verifying_partitions_keep_power_on", NULL);
        else if (model.job.state == XJ_INST_NATIVE_JOB_CANCELLED)
            title = xapi_Translate(language, "installer.the_queued_job_was_cancelled", NULL);
        else if (model.job.state == XJ_INST_NATIVE_JOB_FAILED)
        {
            title = xapi_Translate(language, "installer.installation_did_not_complete_review_the_error_before_selecting_a", NULL);
            color = red;
        }
    }
    label(44, 152, title, color);
    unsigned progress = model.have_job ? model.job.progress_permille : 0;
    if (!model.succeeded() && progress >= 1000) progress = 999;
    if (model.succeeded()) progress = 1000;
    const int bar_left = 44, bar_right = (int)width - 44;
    rect(bar_left, 200, bar_right, 226, 0xD7EAFFFF);
    int fill = (bar_right - bar_left - 2) * (int)progress / 1000;
    if (fill) rect(bar_left + 1, 201, bar_left + fill, 225, color);
    char percentage[32];
    snprintf(percentage, sizeof(percentage), "%u.%u%%", progress / 10, progress % 10);
    label((int)width - 150, 174, percentage, color);
    label(44, 246, partitions.enabled && partitions.action ?
        (model.succeeded() ? (language == XJ380_LANGUAGE_ZH_CN ? "变更已同步。" : "Changes synchronized.") :
         (language == XJ380_LANGUAGE_ZH_CN ? "正在处理分区，请保持电源连接。" : "Processing the partition. Keep power on.")) :
        progress_stage_text(model.succeeded() ? XJ_INST_NATIVE_STAGE_COMPLETE : model.job.progress_stage), color);
    if (model.have_job && model.job.error)
    {
        char value[96];
        snprintf(value, sizeof(value), "%s %lld", xapi_Translate(language, "installer.job_error", NULL), (long long)model.job.error);
        label(44, 282, value, red);
    }
    else if (model.have_job && model.job.total_units && !model.succeeded())
    {
        char value[160];
        if (model.job.progress_stage == XJ_INST_NATIVE_STAGE_COPYING)
        {
            char completed[48], total[48];
            bytes_text(model.job.completed_units, completed, sizeof(completed));
            bytes_text(model.job.total_units, total, sizeof(total));
            snprintf(value, sizeof(value), "%s / %s", completed, total);
        }
        else snprintf(value, sizeof(value), "%s: %llu / %llu", xapi_Translate(language, "installer.step_work_completed", NULL),
            (unsigned long long)model.job.completed_units, (unsigned long long)model.job.total_units);
        label(44, 282, value, muted);
    }
    if (model.succeeded() && partitions.enabled && partitions.action)
    {
        label(44, 282, language == XJ380_LANGUAGE_ZH_CN ? "分区操作已完成，可返回继续安装。" : "Partition operation complete. Return to continue installation.");
        button(24, int(height) - 60, 174, int(height) - 20, language == XJ380_LANGUAGE_ZH_CN ? "返回分区列表" : "Partitions");
    }
    else if (model.succeeded())
    {
        label(44, 282, xapi_Translate(language, "installer.shut_down_remove_the_installation_media_then_boot_from_the_target", NULL));
        char size[48], value[160];
        bytes_text(model.job.package_data_bytes, size, sizeof(size));
        snprintf(value, sizeof(value), "%s %llu / %s", xapi_Translate(language, "installer.complete_package_records_data", NULL),
            (unsigned long long)model.job.package_records, size);
        if (height >= 600) label(44, 324, value, muted);
        button((int)width - 210, (int)height - 60, (int)width - 24, (int)height - 20,
            xapi_Translate(language, "installer.shut_down", NULL));
    }
    else if (model.terminal() && !model.uncertain() && !model.query_failed)
        button(24, (int)height - 60, 174, (int)height - 20, xapi_Translate(language, "installer.back_to_targets", NULL));
    else if (model.have_job && model.job.state == XJ_INST_NATIVE_JOB_QUEUED && !model.query_failed)
        button(24, (int)height - 60, 194, (int)height - 20, xapi_Translate(language, "installer.cancel_queued_job", NULL));
    if (model.query_failed)
        button(24, (int)height - 60, 194, (int)height - 20, xapi_Translate(language, "installer.retry_status", NULL));
    if (height >= 600)
        label(44, 376, xapi_Translate(language, "installer.completion_requires_full_verification_and_final_sync", NULL), muted);
    if (model.cleanup_error)
        label(44, (int)height - 166, xapi_Translate(language, "installer.unused_target_cleanup_failed_the_submitted_job_remains_kernel_own", NULL), red);
    footer();
}

#include "partition_ui.h"

void render()
{
    if (small_window())
    {
        header(xapi_Translate(language, "installer.window_too_small_install_actions_are_disabled", NULL));
        label(24, 140, xapi_Translate(language, "installer.use_a_display_area_of_at_least_640_480", NULL), white);
    }
    else if (partitions.enabled && page == Home) draw_partition_home();
    else if (partitions.enabled && page == Confirm) draw_partition_confirm();
    else if (page == Confirm) draw_confirm();
    else if (page == Progress) draw_progress();
    else draw_home();
    xapi_RefreshWindow(window_handle);
    // Queued clicks from an older rendered page cannot confirm a new page.
    __atomic_add_fetch(&display_frame, 1, __ATOMIC_RELEASE);
    dirty = false;
}

void close_ui()
{
    xj_inst_native_i64 result = model.close();
    if (result < 0)
    {
        set_notice(xapi_Translate(language, "installer.unable_to_release_idle_references_job_tracking_is_retained", NULL));
        return;
    }
    leave_requested = true;
}

// Mouse and keyboard activations share the same owner-thread submission path.
// Enter only opens review; a different key (F8) is required to erase the disk.
void submit_installation()
{
    if (!model.can_confirm() || !authorize()) return;
    if (!model.submit())
    {
        notice[0] = 0;
        page = Progress;
        poll_ticks = 0;
    }
    else
    {
        page = Home;
        set_notice(xapi_Translate(language, "installer.request_refused_refresh_targets_and_confirm_again", NULL));
    }
    dirty = true;
}

void shutdown_after_success()
{
    if (!model.succeeded() || (partitions.enabled && partitions.action)) return;
    INT64 result = (INT64)xapi_PowerAction(XPOWER_SHUTDOWN);
    if (result < 0)
        set_notice(xapi_Translate(language, "installer.shutdown_was_refused_the_verified_result_is_retained", NULL));
}

void key_down(UINT64 key)
{
    if (key == XKEY_F2)
    {
        language = (language + 1) % XJ380_LANGUAGE_COUNT;
        dirty = true;
        return;
    }
    if (small_window()) return;
    if (partitions.enabled && page != Progress)
    {
        if (key == XKEY_F5 && page == Home) refresh_targets();
        else if (key == XKEY_ESC) { page = Home; dirty = true; }
        else if (page == Home)
        {
            if (key == '\n' || key == XKEY_ENTER) partition_review(0);
            else if (key == XKEY_F3) partition_review(1);
            else if (key == XKEY_DELETE) partition_review(2);
            else if (key == XKEY_F6) partition_review(3);
            else if (key == XKEY_F7) { partitions.next_esp(); dirty = true; }
            else if (key == XKEY_UP || key == XKEY_DOWN)
            {
                int next = partitions.selected + (key == XKEY_UP ? -1 : 1);
                if (next >= 0 && partitions.choose(unsigned(next)))
                { first_row = unsigned(next) / partition_visible_rows() * partition_visible_rows(); dirty = true; }
            }
        }
        else if (key == XKEY_F8) submit_partition_operation();
        else if (key == XKEY_F6 && partitions.action == 3 &&
                 !(partitions.value(partitions.selected).flags & XJ_INST_NATIVE_PARTITION_ESP))
        { partitions.filesystem = partitions.filesystem % 4 + 1; dirty = true; }
        else if (!partitions.value(partitions.selected).number)
        {
            unsigned length = strlen(partition_size);
            if (partition_size_selected && ((key >= '0' && key <= '9') || key == '\b' || key == 127))
            { length = 0; partition_size[0] = 0; partition_size_selected = false; }
            if (key >= '0' && key <= '9' && length + 1 < sizeof(partition_size))
            { partition_size[length] = char(key); partition_size[length + 1] = 0; dirty = true; }
            else if ((key == '\b' || key == 127) && length) { partition_size[length - 1] = 0; dirty = true; }
        }
        return;
    }
    if (page == Home)
    {
        if (key == XKEY_F5) refresh_targets();
        // PS/2 and USB currently publish Enter as LF; retain the public enum
        // value for callers that supply canonical special-key events.
        else if ((key == '\n' || key == XKEY_ENTER) && model.can_confirm()) { page = Confirm; dirty = true; }
        else if ((key == XKEY_UP || key == XKEY_DOWN) && model.targets.count)
        {
            int selected = model.selected + (key == XKEY_UP ? -1 : 1);
            if (selected >= 0 && model.choose((unsigned)selected))
            {
                first_row = (unsigned)selected / visible_rows() * visible_rows();
                dirty = true;
            }
        }
    }
    else if (page == Confirm)
    {
        if (key == XKEY_ESC) { page = Home; dirty = true; }
        else if (key == XKEY_F8) submit_installation();
    }
    else if (key == XKEY_F12) shutdown_after_success();
}

void click(UINT64 x, UINT64 y)
{
    if (inside(x, y, (int)width - 292, 20, (int)width - 202, 60)) language = XJ380_LANGUAGE_ZH_CN;
    else if (inside(x, y, (int)width - 192, 20, (int)width - 102, 60)) language = XJ380_LANGUAGE_EN_US;
    else if (inside(x, y, (int)width - 92, 20, (int)width - 16, 60)) { close_ui(); return; }
    else if (small_window()) return;
    else if (partitions.enabled && page != Progress)
    {
        if (page == Home)
        {
            unsigned visible = partition_visible_rows();
            for (unsigned row = 0; row < visible && first_row + row < partitions.count; ++row)
                if (inside(x, y, 40, 160 + int(row) * 42, int(width) - 40, 196 + int(row) * 42))
                { partitions.choose(first_row + row); dirty = true; return; }
            int nav = int(height) - 237;
            int controls = int(height) - 190, span = (int(width) - 90) / 4;
            if (inside(x, y, 40, nav, 124, nav + 32) && first_row)
                first_row = first_row > visible ? first_row - visible : 0;
            else if (inside(x, y, 136, nav, 220, nav + 32) && first_row + visible < partitions.count)
                first_row += visible;
            else if (inside(x, y, 40, controls, 40 + span, controls + 34)) partition_review(1);
            else if (inside(x, y, 50 + span, controls, 50 + 2 * span, controls + 34)) partition_review(2);
            else if (inside(x, y, 60 + 2 * span, controls, 60 + 3 * span, controls + 34)) partition_review(3);
            else if (inside(x, y, 70 + 3 * span, controls, 70 + 4 * span, controls + 34)) partitions.next_esp();
            else if (inside(x, y, 24, int(height) - 60, 174, int(height) - 20)) refresh_targets();
            else if (inside(x, y, int(width) - 210, int(height) - 60, int(width) - 24, int(height) - 20)) partition_review(0);
        }
        else
        {
            if (inside(x, y, 24, int(height) - 60, 174, int(height) - 20)) page = Home;
            else if (inside(x, y, 44, 246, 440, 280) && !partitions.value(partitions.selected).number)
                partition_size_selected = true;
            else if (inside(x, y, 44, 286, 460, 324) && partitions.action == 3 &&
                     !(partitions.value(partitions.selected).flags & XJ_INST_NATIVE_PARTITION_ESP))
                partitions.filesystem = partitions.filesystem % 4 + 1;
            else if (inside(x, y, int(width) - 262, int(height) - 60, int(width) - 24, int(height) - 20))
                submit_partition_operation();
        }
    }
    else if (page == Home)
    {
        unsigned rows = visible_rows();
        int left = left_width();
        for (unsigned row = 0; row < rows && first_row + row < model.targets.count; ++row)
            if (inside(x, y, 40, 164 + (int)row * 52, left, 208 + (int)row * 52))
            {
                model.choose(first_row + row);
                dirty = true;
                return;
            }
        int controls = (int)height - 194;
        if (inside(x, y, 40, controls, 124, controls + 36) && first_row)
            first_row = first_row > rows ? first_row - rows : 0;
        else if (inside(x, y, 136, controls, 220, controls + 36) && first_row + rows < model.targets.count)
            first_row += rows;
        else if (inside(x, y, 24, (int)height - 60, 174, (int)height - 20)) refresh_targets();
        else if (inside(x, y, (int)width - 210, (int)height - 60, (int)width - 24, (int)height - 20) &&
                 model.can_confirm()) page = Confirm;
    }
    else if (page == Confirm)
    {
        if (inside(x, y, 24, (int)height - 60, 174, (int)height - 20)) page = Home;
        else if (inside(x, y, (int)width - 262, (int)height - 60, (int)width - 24, (int)height - 20) &&
                 model.can_confirm()) submit_installation();
    }
    else
    {
        if (model.succeeded() &&
            inside(x, y, (int)width - 210, (int)height - 60, (int)width - 24, (int)height - 20))
            shutdown_after_success();
        else if (inside(x, y, 24, (int)height - 60, 194, (int)height - 20))
        {
            if (model.query_failed) { if (authorize()) model.poll(); }
            else if (model.terminal() && !model.uncertain())
            {
                if (!model.release_terminal()) { page = Home; refresh_targets(); }
            }
            else if (model.have_job && model.job.state == XJ_INST_NATIVE_JOB_QUEUED) model.cancel_queued();
        }
    }
    dirty = true;
}

void message_handler(UINT64 type, UINT64 h_data, UINT64 l_data)
{
    if (type != MSG_LBUTTON && type != MSG_RESIZE && type != MSG_KEYDOWN) return;
    inputs.push({type, h_data, l_data, __atomic_load_n(&display_frame, __ATOMIC_ACQUIRE)});
}

int run(int argc, char *argv[], char *envp[])
{
    (void)argc; (void)argv; (void)envp;
    language = xj380_read_language();
    model.initialize();
    XWINDOW window = {};
    window.title = (char *)xapi_Translate(language, "installer.xj380_installer", NULL);
    window.sets = XWIN_FULL_SCR;
    xapi_CreateWindow(&window_handle, &window);
    if (!window_handle) return 1;
    xapi_GetWindowSize(window_handle, &width, &height);
    SetMsgPrcor(window_handle, message_handler);
    refresh_targets();
    while (!leave_requested)
    {
        if (inputs.take_overflow()) set_notice(xapi_Translate(language, "installer.input_queue_full_repeat_the_action", NULL));
        if (dirty) render();
        installer_ui::InputEvent event;
        while (inputs.pop(&event))
        {
            if (event.type == MSG_RESIZE)
            {
                width = event.first;
                height = event.second;
                dirty = true;
                break;
            }
            if (event.frame != __atomic_load_n(&display_frame, __ATOMIC_ACQUIRE)) continue;
            if (event.type == MSG_KEYDOWN) key_down(event.second);
            else click(event.first, event.second);
            break;
        }
        if (model.has_job() && !model.query_failed && ++poll_ticks >= 5)
        {
            model.poll();
            poll_ticks = 0;
            dirty = true;
        }
        if (dirty && !leave_requested) render();
        xapi_Sleep(100);
    }
    xapi_CloseWindow(window_handle);
    return 0;
}
} // namespace

extern "C" int installer_main_cpp(int argc, char *argv[], char *envp[]) asm("_Z4mainiPPcS0_");
extern "C" int installer_main_cpp(int argc, char *argv[], char *envp[])
{
    return run(argc, argv, envp);
}

extern "C" int main(int argc, char *argv[], char *envp[])
{
    return run(argc, argv, envp);
}
