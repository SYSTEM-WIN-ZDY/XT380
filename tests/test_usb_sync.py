# SPDX-License-Identifier: Apache-2.0
"""Execute native USB durability commands, error propagation and slot lifetime."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from test_block_access import function

ROOT = Path(__file__).resolve().parents[1]


class UsbSyncTests(unittest.TestCase):
    def test_flush_command_and_disconnect_lifetime(self):
        msc = (ROOT / 'OpenXJ380/kmod/xhci/usb_msc.cpp').read_text()
        xhci = (ROOT / 'OpenXJ380/kmod/xhci/xhci.cpp').read_text()
        source = r'''
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
constexpr unsigned IOBLKSYNC=0x5461, SCSI_SYNCHRONIZE_CACHE_10=0x35;
struct xhci_controller {};
struct xhci_slot_state;
struct xhci_msc_state {
    bool ready=true, disconnected=false, hardware_read_only=false, boot_source_read_only=false;
    unsigned io_lock=0, io_users=0;
    xhci_slot_state *slot=nullptr;
    xhci_controller *controller=nullptr;
};
struct xhci_slot_state { xhci_msc_state msc; };
struct device_t { size_t vdiskid; };
static xhci_msc_state *g_usb_msc_by_drive[256];
static unsigned registry_locked, commands;
static int transport_result;
static bool disconnect_during_flush;
class UsbMscRegistryLock {
public:
    UsbMscRegistryLock() { assert(!registry_locked); ++registry_locked; }
    ~UsbMscRegistryLock() { --registry_locked; }
};
static int xhci_msc_bot_command(xhci_controller *controller, xhci_slot_state *slot,
    const void *data, uint8_t length, void *payload, uint32_t bytes, bool in, bool direct, uint32_t *actual)
{
    assert(!registry_locked && controller && slot);
    assert(slot->msc.io_lock==1 && slot->msc.io_users==1);
    const uint8_t expected[10]={0x35};
    assert(length==10 && !memcmp(data, expected, 10));
    assert(!payload && !bytes && !in && !direct && !actual);
    ++commands;
    if (disconnect_during_flush) {
        UsbMscRegistryLock lock;
        slot->msc.disconnected=true;
        g_usb_msc_by_drive[7]=nullptr;
        // Removal must quarantine this slot until the in-flight user releases it.
        assert(slot->msc.io_users==1);
        return -ENODEV;
    }
    return transport_result;
}
''' + function(xhci, 'int xhci_msc_scsi_sync_cache(') + '\n' + function(msc, 'static int usb_msc_device_ioctl(') + r'''
int main()
{
    xhci_controller controller;
    xhci_slot_state slot;
    slot.msc.slot=&slot; slot.msc.controller=&controller;
    g_usb_msc_by_drive[7]=&slot.msc;
    device_t device{7}, invalid{256};
    assert(usb_msc_device_ioctl(nullptr, IOBLKSYNC, nullptr)==-ENODEV);
    assert(usb_msc_device_ioctl(&invalid, IOBLKSYNC, nullptr)==-ENODEV);
    assert(usb_msc_device_ioctl(&device, 0, nullptr)==-EOPNOTSUPP);
    for (bool *guard : {&slot.msc.hardware_read_only, &slot.msc.boot_source_read_only}) {
        *guard=true;
        assert(usb_msc_device_ioctl(&device, IOBLKSYNC, nullptr)==-EROFS);
        assert(!commands && !slot.msc.io_lock && !slot.msc.io_users);
        *guard=false;
    }
    assert(!usb_msc_device_ioctl(&device, IOBLKSYNC, nullptr));
    assert(commands==1 && !slot.msc.io_lock && !slot.msc.io_users);
    transport_result=-EIO;
    assert(usb_msc_device_ioctl(&device, IOBLKSYNC, nullptr)==-EIO);
    assert(commands==2 && !slot.msc.io_lock && !slot.msc.io_users);
    disconnect_during_flush=true;
    assert(usb_msc_device_ioctl(&device, IOBLKSYNC, nullptr)==-ENODEV);
    assert(commands==3 && !slot.msc.io_lock && !slot.msc.io_users);
    assert(usb_msc_device_ioctl(&device, IOBLKSYNC, nullptr)==-ENODEV && commands==3);
}
'''
        source = '#include <initializer_list>\n' + source
        with tempfile.TemporaryDirectory(prefix='xj380-usb-sync-') as temporary:
            work = Path(temporary)
            (work / 'sync.cpp').write_text(source)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                            str(work / 'sync.cpp'), '-o', str(work / 'sync')], check=True, timeout=60)
            subprocess.run([str(work / 'sync')], check=True, timeout=20,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
