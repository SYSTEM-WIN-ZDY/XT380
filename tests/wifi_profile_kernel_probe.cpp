// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <fs/ext4/ext4.h>
#include <fs/vfs/vfs.h>
#include <krlibc.h>
#include <net/xnet_wifi_provider.h>
#include <power.h>
#include <proto.hpp>
#include <syscall/syscall.h>
#include <task/pcb.h>
#include <task/scheduler.h>

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
void wifi_profile_mount_probe() __asm__("__wrap__Z10mount_rootv");
extern EFI_SYSTEM_TABLE *EFI_ST;
extern BOOT_CONFIG *EFI_BC;

namespace
{
constexpr char FILE_PATH[] = "/config/network/wifi.conf";
constexpr char FAT_SLOT[] = "/config/network/wifi.0.cfg";
constexpr uint8_t SSID[] = "XJ380 synthetic profile";
constexpr uint8_t NEW_SSID[] = "XJ380 newer profile";
constexpr uint8_t PMK[32] = {0xab, 0xcd, 0xef};
constexpr char PROFILE[] = "ssid=XJ380 synthetic profile\n"
                           "psk=abcdef0000000000000000000000000000000000000000000000000000000000\n";

bool has_ssid(const uint8_t *data, int bytes, const uint8_t *ssid, size_t length)
{
    // Check the full key as well as the SSID returned by the boot reader.
    const char *key = strchr(PROFILE, '\n');
    return bytes == int(5 + length + strlen(key)) && !memcmp(data, "ssid=", 5) &&
           !memcmp(data + 5, ssid, length) && !memcmp(data + 5 + length, key, strlen(key));
}

void probe()
{
    auto root = vfs_open("/");
    const bool ext4 = ext4fs_owns_node(root);
    if (root) vfs_close(root);
    auto existing = vfs_open_no_follow(ext4 ? FILE_PATH : FAT_SLOT);
    uint8_t data[128] = {};
    int bytes = xnet_wifi_profile_read(data, sizeof(data));
    const char *phase;
    int result = 0;
    if (ext4 && existing)
    {
        phase = "ext4-read-forget";
        struct stat info = {};
        bool valid = !ext4fs_stat(existing, &info) && (info.st_mode & 0777) == 0600 &&
                     !info.st_uid && !info.st_gid && has_ssid(data, bytes, SSID, sizeof(SSID) - 1);
        result = vfs_close(existing);
        if (!valid) result = -EIO;
        if (!result) result = xnet_wifi_profile_forget();
    }
    else if (!existing)
    {
        phase = ext4 ? "ext4-save" : "fat32-save";
        result = bytes ? -EIO : xnet_wifi_profile_save(SSID, sizeof(SSID) - 1, PMK);
        if (!result && !has_ssid(data, xnet_wifi_profile_read(data, sizeof(data)), SSID, sizeof(SSID) - 1))
            result = -EIO;
        if (!result && !ext4) result = xnet_wifi_profile_save(NEW_SSID, sizeof(NEW_SSID) - 1, PMK);
    }
    else
    {
        result = vfs_close(existing);
        if (has_ssid(data, bytes, NEW_SSID, sizeof(NEW_SSID) - 1))
        {
            phase = "fat32-read-newest";
            if (!result) result = xnet_wifi_profile_save(NEW_SSID, sizeof(NEW_SSID) - 1, PMK);
        }
        else if (has_ssid(data, bytes, SSID, sizeof(SSID) - 1))
        {
            phase = "fat32-fallback-forget";
            if (!result) result = xnet_wifi_profile_forget();
        }
        else
        {
            phase = "fat32-disabled-fallback";
            if (bytes) result = -EIO;
            if (!result) result = xnet_wifi_profile_forget();
        }
    }
    if (!result && (!strcmp(phase, "fat32-fallback-forget") || !strcmp(phase, "ext4-read-forget") ||
                    !strcmp(phase, "fat32-disabled-fallback")) && xnet_wifi_profile_read(data, sizeof(data)))
        result = -EEXIST;
    write_serial_fmt("WIFI_PROFILE_PROBE %s phase=%s result=%d\n", result ? "FAIL" : "PASS", phase, result);
    scheduler_sleep_ns(100000000ULL);
    power_shutdown(EFI_ST, EFI_BC);
}
}

void wifi_profile_mount_probe()
{
    real_mount_root();
    create_kernel_thread(reinterpret_cast<void *>(probe), nullptr, "Wi-Fi persistence probe", nullptr);
}
