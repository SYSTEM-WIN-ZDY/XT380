#pragma once
// SPDX-License-Identifier: Apache-2.0
// Included inside the installer's owner-thread UI namespace.
const char *partition_text(const char *chinese, const char *english)
{
    return language == XJ380_LANGUAGE_ZH_CN ? chinese : english;
}

const char *filesystem_name(unsigned fs)
{
    switch (fs)
    {
    case 1: return "FAT32";
    case 2: return "ext4";
    case 3: return "exFAT";
    case 4: return "NTFS";
    default: return partition_text("未知", "Unknown");
    }
}

unsigned partition_visible_rows()
{
    unsigned rows = height > 370 ? unsigned(height - 370) / 42 : 1;
    return rows > 8 ? 8 : rows ? rows : 1;
}

void partition_name(unsigned index, char *output, unsigned bytes)
{
    const auto &ref = partitions.rows[index];
    auto       &row = partitions.value(index);
    if (row.number)
        snprintf(output, bytes, partition_text("硬盘 %u 分区 %u", "Disk %u Partition %u"), ref.disk, row.number);
    else
        snprintf(output, bytes,
                 row.flags & XJ_INST_NATIVE_PARTITION_READONLY
                     ? partition_text("硬盘 %u（无法读取分区表）", "Disk %u (unavailable partition table)")
                     : partition_text("硬盘 %u 未分配空间", "Disk %u Unallocated space"),
                 ref.disk);
}

void partition_review(unsigned action)
{
    if (!partitions.writable() || model.has_job()) return;
    auto &row = partitions.value(partitions.selected);
    if ((action == 1 && row.number) || ((action == 2 || action == 3) && !row.number) ||
        (!action && (row.flags & XJ_INST_NATIVE_PARTITION_ESP)))
        return;
    partitions.action = action;
    partitions.filesystem =
        row.flags & XJ_INST_NATIVE_PARTITION_ESP ? XJ_INST_NATIVE_FILESYSTEM_FAT32 : XJ_INST_NATIVE_FILESYSTEM_EXT4;
    snprintf(partition_size, sizeof(partition_size), "%llu", (unsigned long long)(row.sectors / 2048));
    partition_size_selected = true;
    page                    = Confirm;
    notice[0]               = 0;
    dirty                   = true;
}

void draw_partition_home()
{
    header(partition_text("选择安装分区", "Choose an installation partition"));
    rect(24, 112, int(width) - 24, int(height) - 142, panel);
    label(40, 124, partition_text("名称", "Name"));
    label(int(width) * 48 / 100, 124, partition_text("文件系统 / 类型", "Filesystem / type"));
    label(int(width) - 145, 124, partition_text("总容量", "Size"));
    unsigned visible = partition_visible_rows();
    for (unsigned row = 0; row < visible && first_row + row < partitions.count; ++row)
    {
        unsigned index = first_row + row;
        auto    &part  = partitions.value(index);
        char     name[128], size[48], type[96];
        partition_name(index, name, sizeof(name));
        bytes_text(part.sectors * 512, size, sizeof(size));
        snprintf(type, sizeof(type), "%s%s", filesystem_name(part.filesystem),
                 part.flags & XJ_INST_NATIVE_PARTITION_ESP        ? " / EFI"
                 : part.flags & XJ_INST_NATIVE_PARTITION_READONLY ? " / MBR"
                                                                  : "");
        int y = 160 + int(row) * 42;
        rect(40, y, int(width) - 40, y + 36, partitions.selected == int(index) ? 0xD7EAFFFF : 0xEDF4FBFF);
        label(48, y + 8, name);
        label(int(width) * 48 / 100, y + 8, part.number ? type : "-");
        label(int(width) - 145, y + 8, size);
    }
    int nav = int(height) - 237;
    button(40, nav, 124, nav + 32, partition_text("上一页", "Prev"), first_row > 0);
    button(136, nav, 220, nav + 32, partition_text("下一页", "Next"), first_row + visible < partitions.count);
    if (partitions.selected >= 0)
    {
        const auto &ref = partitions.rows[partitions.selected];
        char        disk[160];
        snprintf(disk, sizeof(disk), "%s%s", model.targets.targets[ref.disk].name,
                 partitions.writable()                    ? ""
                 : partitions.disks[ref.disk].scheme == 2 ? partition_text("：MBR 仅显示", ": MBR is display-only")
                                                          : partition_text("：不支持编辑", ": editing unavailable"));
        label(236, nav + 8, disk, muted);
    }
    bool writable = partitions.writable();
    bool occupied = partitions.selected >= 0 && partitions.value(partitions.selected).number;
    int  controls = int(height) - 190;
    int  span     = (int(width) - 90) / 4;
    button(40, controls, 40 + span, controls + 34, partition_text("新建", "New"), writable && !occupied);
    button(50 + span, controls, 50 + span * 2, controls + 34, partition_text("删除", "Delete"), writable && occupied);
    button(60 + span * 2, controls, 60 + span * 3, controls + 34, partition_text("格式化", "Format"),
           writable && occupied);
    button(70 + span * 3, controls, 70 + span * 4, controls + 34, partition_text("选择 ESP (F7)", "Choose ESP (F7)"),
           writable);
    button(24, int(height) - 60, 174, int(height) - 20, partition_text("刷新", "Refresh"));
    button(int(width) - 210, int(height) - 60, int(width) - 24, int(height) - 20, partition_text("下一步", "Review"),
           writable && !(occupied && (partitions.value(partitions.selected).flags & XJ_INST_NATIVE_PARTITION_ESP)));
    if (partitions.esp >= 0)
    {
        char name[128], value[192];
        partition_name(partitions.esp, name, sizeof(name));
        snprintf(value, sizeof(value), "ESP: %s%s", name,
                 partitions.cross_disk ? partition_text("（跨盘，启动依赖此盘）", " (cross-disk boot dependency)")
                                       : "");
        if (!notice[0]) label(24, int(height) - 94, value, white);
    }
    else if (!notice[0])
        label(24, int(height) - 94,
              partition_text("将从所选区域创建 100 MiB ESP；可点“选择 ESP”复用其他盘",
                             "Create a 100 MiB ESP, or choose an existing ESP"),
              white);
    if (notice[0] || model.error) footer();
}

void draw_partition_confirm()
{
    header(partition_text("确认分区变更", "Review partition changes"));
    rect(24, 112, int(width) - 24, int(height) - 142, panel);
    char name[128];
    partition_name(partitions.selected, name, sizeof(name));
    label(44, 140, name, blue);
    const char *actions[] = {
        partition_text("安装 XJ380", "Install XJ380"), partition_text("新建分区", "Create partition"),
        partition_text("删除分区", "Delete partition"), partition_text("格式化分区", "Format partition")};
    label(44, 180, actions[partitions.action], blue);
    label(
        44, 220,
        partition_text("此操作将清除所选分区中的现有数据。", "Existing data in the selected partition will be erased."),
        red);
    if (!partitions.value(partitions.selected).number)
    {
        char value[96];
        snprintf(value, sizeof(value), partition_text("容量（MiB）：%s", "Size (MiB): %s"), partition_size);
        button(44, 246, 440, 280, value);
    }
    if (partitions.action == 3)
    {
        char value[96];
        snprintf(value, sizeof(value), partition_text("格式：%s（点击切换 / F6）", "Format: %s (click / F6)"),
                 filesystem_name(partitions.filesystem));
        button(44, 286, 460, 324, value, !(partitions.value(partitions.selected).flags & XJ_INST_NATIVE_PARTITION_ESP));
    }
    else if (!partitions.action)
    {
        label(44, 286,
              partitions.esp >= 0 ? partition_text("所选分区全部用于 ext4；保留已有 ESP 文件。",
                                                   "Use the selected partition for ext4; preserve existing ESP files.")
                                  : partition_text("创建 100 MiB FAT32 ESP，其余用于 ext4。",
                                                   "Create a 100 MiB FAT32 ESP; use the remainder for ext4."));
        if (partitions.cross_disk)
            label(44, 326,
                  partition_text("启动将依赖另一块硬盘，请保持它连接。",
                                 "Booting will require the other disk to remain connected."),
                  red);
    }
    button(24, int(height) - 60, 174, int(height) - 20, partition_text("返回", "Back"));
    button(int(width) - 262, int(height) - 60, int(width) - 24, int(height) - 20,
           partition_text("确认执行（F8）", "Apply (F8)"));
    footer();
}

void submit_partition_operation()
{
    if (!partitions.writable() || !authorize()) return;
    xj_inst_partition_request input;
    partitions.request(model, input);
    if (!input.partition)
    {
        unsigned long long mib = 0;
        for (const char *p = partition_size; *p; ++p)
        {
            if (*p < '0' || *p > '9' || mib > (~0ULL - 9) / 10)
            {
                model.error = -22;
                dirty       = true;
                return;
            }
            mib = mib * 10 + unsigned(*p - '0');
        }
        if (!mib || mib > input.sectors / 2048)
        {
            model.error = -22;
            dirty       = true;
            return;
        }
        input.sectors = mib * 2048;
    }
    if (!partitions.submit(model, input))
    {
        page       = Progress;
        poll_ticks = 0;
        notice[0]  = 0;
    }
    dirty = true;
}
