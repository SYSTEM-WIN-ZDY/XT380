#pragma once
// SPDX-License-Identifier: Apache-2.0

#include <installer_native.h>

namespace installer_ui
{
// Main-thread state only. Callback input must pass through InputQueue, so every
// selection, submission, query and cleanup uses the same kernel handle owner.
struct NativeModel
{
    xj_inst_native_info info;
    xj_inst_native_targets targets;
    xj_inst_native_handle handle;
    xj_inst_native_job job;
    int selected;
    xj_inst_native_u32 filesystem;
    xj_inst_native_i64 error, cleanup_error;
    bool have_info, have_job, query_failed;

    void initialize()
    {
        xj_inst_native_initialize(&info, sizeof(info));
        xj_inst_native_initialize(&targets, sizeof(targets));
        xj_inst_native_initialize(&handle, sizeof(handle));
        xj_inst_native_initialize(&job, sizeof(job));
        selected = -1;
        filesystem = XJ_INST_NATIVE_FILESYSTEM_EXT4;
        error = cleanup_error = 0;
        have_info = have_job = query_failed = false;
    }

    bool ready() const
    {
        const xj_inst_native_u64 required = XJ_INST_NATIVE_INFO_SESSION | XJ_INST_NATIVE_INFO_READY |
                                           XJ_INST_NATIVE_INFO_EXT4;
        return have_info && (info.flags & required) == required && info.session_epoch && info.package_bytes &&
               info.filesystem == XJ_INST_NATIVE_FILESYSTEM_EXT4 &&
               info.language == XJ_INST_NATIVE_LANGUAGE_PACKAGE && info.components == XJ_INST_NATIVE_COMPONENTS_FULL;
    }

    bool has_job() const { return handle.handle != 0; }

    bool supports_filesystem(xj_inst_native_u32 value) const
    {
        return have_info && value == XJ_INST_NATIVE_FILESYSTEM_EXT4 && (info.flags & XJ_INST_NATIVE_INFO_EXT4);
    }

    bool choose_filesystem(xj_inst_native_u32 value)
    {
        if (has_job() || !ready() || !supports_filesystem(value)) return false;
        filesystem = value;
        return true;
    }

    bool terminal() const
    {
        return has_job() && have_job && job.state >= XJ_INST_NATIVE_JOB_SUCCEEDED &&
               job.state <= XJ_INST_NATIVE_JOB_QUARANTINED;
    }

    bool uncertain() const
    {
        return has_job() && have_job &&
               ((job.flags & (XJ_INST_NATIVE_JOB_OUTCOME_UNKNOWN | XJ_INST_NATIVE_JOB_IO_FAILED)) ||
                job.state == XJ_INST_NATIVE_JOB_QUARANTINED ||
                (job.state == XJ_INST_NATIVE_JOB_FAILED && (job.flags & XJ_INST_NATIVE_JOB_IO_STARTED)) ||
                (job.state == XJ_INST_NATIVE_JOB_SUCCEEDED &&
                 (job.error || !(job.flags & XJ_INST_NATIVE_JOB_ACTIVATION_DURABLE))));
    }

    bool succeeded() const
    {
        return !query_failed && terminal() && !uncertain() && !job.error && job.state == XJ_INST_NATIVE_JOB_SUCCEEDED &&
               (job.flags & XJ_INST_NATIVE_JOB_ACTIVATION_DURABLE);
    }

    xj_inst_native_i64 release_targets()
    {
        xj_inst_native_i64 result = xapi_InstallerNativeReleaseTargets(&targets);
        if (result < 0) { cleanup_error = result; return result; }
        xj_inst_native_initialize(&targets, sizeof(targets));
        selected = -1;
        cleanup_error = 0;
        return 0;
    }

    xj_inst_native_i64 refresh_info()
    {
        if (has_job()) return error = -16;
        xj_inst_native_i64 result = release_targets();
        if (result < 0) return error = result;
        result = xapi_InstallerNativeInfo(&info);
        have_info = result == 0;
        if (have_info && !supports_filesystem(filesystem)) filesystem = XJ_INST_NATIVE_FILESYSTEM_EXT4;
        error = result;
        return result;
    }

    xj_inst_native_i64 enumerate()
    {
        if (has_job()) return error = -16;
        if (!ready()) return error = -19;
        if (targets.count) return error = -16;
        xj_inst_native_i64 result = xapi_InstallerNativeEnumerate(&targets);
        if (result < 0) return error = result;
        if (targets.session_epoch != info.session_epoch)
        {
            release_targets();
            return error = -116;
        }
        selected = targets.count ? 0 : -1;
        error = 0;
        return 0;
    }

    bool choose(unsigned index)
    {
        if (has_job() || cleanup_error || !ready() || index >= targets.count ||
            !targets.targets[index].handle) return false;
        selected = (int)index;
        return true;
    }

    bool can_confirm() const
    {
        return !has_job() && !cleanup_error && ready() && supports_filesystem(filesystem) &&
               selected >= 0 && (unsigned)selected < targets.count &&
               targets.targets[selected].handle && targets.session_epoch == info.session_epoch;
    }

    xj_inst_native_i64 submit()
    {
        if (!can_confirm()) return error = -19;
        xj_inst_native_submit request;
        xj_inst_native_initialize(&request, sizeof(request));
        request.session_epoch = info.session_epoch;
        request.target_handle = targets.targets[selected].handle;
        request.components = XJ_INST_NATIVE_COMPONENTS_FULL;
        request.filesystem = filesystem;
        request.mode = XJ_INST_NATIVE_MODE_FRESH;
        request.language = XJ_INST_NATIVE_LANGUAGE_PACKAGE;
        xj_inst_native_i64 result = xapi_InstallerNativeSubmit(&request, &handle);
        if (result < 0)
        {
            // A rejected submit may have consumed/cancelled its target handle.
            // Release the old list, then require an explicit fresh enumeration.
            release_targets();
            selected = -1;
            return error = result;
        }
        // Submit consumes this selection. Cleanup failures must not turn an
        // already-started job into a displayed "not started" error.
        targets.targets[selected].handle = 0;
        release_targets();
        have_job = query_failed = false;
        error = 0;
        return 0;
    }

    xj_inst_native_i64 poll()
    {
        if (!has_job()) return error = -19;
        xj_inst_native_job next;
        xj_inst_native_i64 result = xapi_InstallerNativeQuery(&handle, &next);
        query_failed = result < 0;
        error = result;
        if (!query_failed) { job = next; have_job = true; }
        return result;
    }

    xj_inst_native_i64 cancel_queued()
    {
        if (!has_job() || !have_job || job.state != XJ_INST_NATIVE_JOB_QUEUED) return error = -16;
        xj_inst_native_i64 result = xapi_InstallerNativeCancel(&handle);
        if (result < 0) return error = result;
        return poll();
    }

    xj_inst_native_i64 release_terminal()
    {
        if (!terminal() || uncertain()) return error = -16;
        xj_inst_native_i64 result = xapi_InstallerNativeReleaseJob(&handle);
        if (result < 0) return error = result;
        xj_inst_native_initialize(&handle, sizeof(handle));
        xj_inst_native_initialize(&job, sizeof(job));
        have_job = query_failed = false;
        error = 0;
        return 0;
    }

    // Closing the UI is not cancellation of a kernel-owned running job.
    xj_inst_native_i64 close()
    {
        xj_inst_native_i64 result = release_targets();
        if (result < 0) return result;
        if (terminal() && !uncertain()) return release_terminal();
        return 0;
    }
};
} // namespace installer_ui
