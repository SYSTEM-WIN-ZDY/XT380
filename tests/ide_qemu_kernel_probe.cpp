// SPDX-License-Identifier: Apache-2.0
// Linked into a disposable test kernel only; the normal image has no probe.
#include <ide/ide.h>
#include <ioctl.h>
#include <krlibc.h>
#include <fs/vfs/vfs.h>

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
void ide_qemu_probe() __asm__("__wrap__Z10mount_rootv");

static constexpr uint64_t probe_lba = (1ULL << 28) + 123;
static uint8_t             expected[3 * 512];
static uint8_t             actual[3 * 512];

void ide_qemu_probe()
{
    real_mount_root();
    for (unsigned i = 0; i < sizeof(expected); ++i) expected[i] = uint8_t((i * 37 + 0x5b) & 0xff);

    int write_error = ide_write(1, expected, 3, probe_lba);
    int read_error  = ide_read(1, actual, 3, probe_lba);
    bool data_match = !read_error && !memcmp(expected, actual, sizeof(expected));
    vfs_node_t disk = vfs_open("/dev/ide1");
    int         flush_error = disk ? vfs_ioctl(disk, IOBLKSYNC, NULL) : -1;
    if (disk) vfs_close(disk);

    bool pass = !write_error && data_match && !flush_error;
    write_serial_fmt("IDE_QEMU %s drive=ide1 lba=%llu sectors=3 write=%d read=%d match=%u flush=%d\n",
                     pass ? "PASS" : "FAIL", probe_lba, write_error, read_error, data_match, flush_error);
}
