#pragma once
// SPDX-License-Identifier: Apache-2.0
#include "native_model.h"

namespace installer_ui {
struct PartitionModel
{
    struct Row
    {
        unsigned disk, row;
    };
    xj_inst_partition_layout disks[XJ_INST_NATIVE_MAX_TARGETS];
    Row                      rows[XJ_INST_NATIVE_MAX_TARGETS * XJ_INST_NATIVE_PARTITION_ROWS];
    unsigned                 count = 0, action = 0, filesystem = XJ_INST_NATIVE_FILESYSTEM_EXT4;
    int                      selected = -1, esp = -1;
    bool                     enabled = false, cross_disk = false;

    xj_inst_partition_row &value(unsigned index)
    {
        return disks[rows[index].disk].rows[rows[index].row];
    }

    bool writable() const
    {
        if (selected < 0 || unsigned(selected) >= count) return false;
        unsigned scheme = disks[rows[selected].disk].scheme;
        return (scheme == 1 || scheme == 3) &&
               !(disks[rows[selected].disk].rows[rows[selected].row].flags &
                 XJ_INST_NATIVE_PARTITION_READONLY); // Empty or GPT; MBR remains display-only.
    }

    bool choose(unsigned index)
    {
        if (index >= count) return false;
        selected   = int(index);
        esp        = -1;
        cross_disk = false;
        for (unsigned i = 0; i < count; ++i)
            if (rows[i].disk == rows[index].disk && (value(i).flags & XJ_INST_NATIVE_PARTITION_ESP) &&
                value(i).filesystem == XJ_INST_NATIVE_FILESYSTEM_FAT32)
            {
                esp = int(i);
                break;
            }
        return true;
    }

    void next_esp()
    {
        if (selected < 0) return;
        int start = esp;
        for (unsigned step = 1; step <= count + 1; ++step)
        {
            int index = (start + int(step)) % int(count + 1);
            if (index == int(count))
            {
                esp        = -1;
                cross_disk = false;
                return;
            }
            if (index == selected || !(value(index).flags & XJ_INST_NATIVE_PARTITION_ESP) ||
                value(index).filesystem != XJ_INST_NATIVE_FILESYSTEM_FAT32 ||
                (value(index).flags & XJ_INST_NATIVE_PARTITION_READONLY))
                continue;
            esp        = index;
            cross_disk = rows[index].disk != rows[selected].disk;
            return;
        }
    }

    void request(NativeModel &native, xj_inst_partition_request &out)
    {
        xj_inst_native_initialize(&out, sizeof(out));
        out.session_epoch = native.info.session_epoch;
        if (selected < 0) return;
        const auto &ref   = rows[selected];
        out.target_handle = native.targets.targets[ref.disk].handle;
        out.fingerprint   = disks[ref.disk].fingerprint;
        out.partition     = value(selected).number;
        out.filesystem    = action ? filesystem : XJ_INST_NATIVE_FILESYSTEM_EXT4;
        out.action        = action;
        if (!out.partition)
        {
            out.first_lba = value(selected).first_lba;
            out.sectors   = value(selected).sectors;
        }
        if (!action && esp >= 0)
        {
            out.esp_handle      = native.targets.targets[rows[esp].disk].handle;
            out.esp_fingerprint = disks[rows[esp].disk].fingerprint;
            out.esp_partition   = value(esp).number;
        }
    }

    xj_inst_native_i64 refresh(NativeModel &native)
    {
        count    = 0;
        selected = esp = -1;
        cross_disk     = false;
        enabled        = (native.info.flags & XJ_INST_NATIVE_INFO_PARTITIONS) != 0;
        if (!enabled || !native.ready()) return 0;
        for (unsigned i = 0; i < native.targets.count; ++i)
        {
            xj_inst_partition_request input;
            xj_inst_native_initialize(&input, sizeof(input));
            input.session_epoch = native.info.session_epoch;
            input.target_handle = native.targets.targets[i].handle;
            auto result         = xapi_InstallerPartitionLayout(&input, &disks[i]);
            if (result < 0)
            {
                // One unsupported/damaged disk must not hide the other disks.
                disks[i]                 = {};
                disks[i].count           = 1;
                disks[i].rows[0].sectors = native.targets.targets[i].bytes / 512;
                disks[i].rows[0].flags   = XJ_INST_NATIVE_PARTITION_READONLY;
                native.error             = result;
            }
            for (unsigned row = 0; row < disks[i].count; ++row)
                rows[count++] = {i, row};
        }
        if (count) choose(0);
        return 0;
    }

    xj_inst_native_i64 submit(NativeModel &native, xj_inst_partition_request &input)
    {
        if (!enabled || !writable() || native.has_job()) return native.error = -22;
        auto result = action ? xapi_InstallerPartitionApply(&input, &native.handle)
                             : xapi_InstallerPartitionInstall(&input, &native.handle);
        if (result < 0) return native.error = result;
        native.targets.targets[rows[selected].disk].handle = 0;
        native.release_targets();
        native.have_job = native.query_failed = false;
        native.error                          = 0;
        return 0;
    }
};
} // namespace installer_ui
