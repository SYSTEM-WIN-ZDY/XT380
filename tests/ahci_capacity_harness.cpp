// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <ahci/ahci.h>

void write_serial_fmt(const char *, ...) {}
bool try_write_serial_fmt(const char *, ...) { return true; }
class AhciOperationGuard { public: bool ready() const { return true; } };
hba_device *hbaDevice[AHCI_MAX_DEVICES];
#include "ahci_capacity_production.inc"

static unsigned submitted;
static uint64_t observed_lba, observed_bytes;
static void submit(hba_device *, blkio_req *request)
{
    ++submitted; observed_lba = request->lba; observed_bytes = request->len; request->status = 0;
}
static void store_be(uint8_t *out, uint64_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i) out[bytes - 1 - i] = uint8_t(value >> (i * 8));
}
static void capacity(hba_device &device, unsigned cdb, uint64_t last, uint32_t bytes, bool valid)
{
    uint8_t storage[17]{};
    unsigned lba_bytes = cdb == SCSI_CDB16 ? 8 : 4;
    // Deliberately unaligned, because the production parser promises byte reads.
    store_be(storage + 1, last, lba_bytes); store_be(storage + 1 + lba_bytes, bytes, 4);
    device.cbd_size = uint8_t(cdb); device.max_lba = 17; device.block_size = 8192;
    scsi_parse_capacity(&device, reinterpret_cast<uint32_t *>(storage + 1));
    if (valid) assert(device.max_lba == last + 1 && device.block_size == bytes);
    else assert(!device.max_lba && !device.block_size);
}
static void request(unsigned cdb)
{
    hba_device disk{}; disk.cbd_size = uint8_t(cdb);
    hba_port data{}; data.device = &disk; hba_port *port = &data;
    hba_cmdt table{}; hba_cmdt *cmd_table = &table;
    sata_reg_fis *cmd_fis = reinterpret_cast<sata_reg_fis *>(table.command_fis);
#include "ahci_capacity_request_production.inc"
    assert(table.command_fis[0] == SATA_REG_FIS_H2D && table.command_fis[2] == ATA_PACKET);
    assert(table.command_fis[3] == 5 && table.command_fis[11] == 0);
    assert(table.command_fis[5] == 0 && table.command_fis[6] == 2); // 512-byte BCL.
    if (cdb == SCSI_CDB12)
    {
        assert(table.atapi_cmd[0] == SCSI_READ_CAPACITY_10);
        for (unsigned i = 1; i < 16; ++i) assert(!table.atapi_cmd[i]);
    }
    else
    {
        assert(table.atapi_cmd[0] == SCSI_READ_CAPACITY_16 && table.atapi_cmd[1] == 0x10);
        assert(table.atapi_cmd[10] == 0 && table.atapi_cmd[11] == 0 &&
               table.atapi_cmd[12] == 2 && table.atapi_cmd[13] == 0);
    }
}
static void runtime_fis(bool write)
{
    sata_reg_fis storage{};
    sata_reg_fis *fis = &storage;
    size_t size = 2048;
#include "atapi_runtime_fis_production.inc"
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(fis);
    assert(bytes[2] == ATA_PACKET && bytes[3] == (write ? 1 : 5) && !bytes[11]);
    assert(bytes[5] == 0 && bytes[6] == 8); // 2048-byte BCL.
}
int main()
{
    hba_device disk{};
    capacity(disk, SCSI_CDB12, 0, 2048, true);
    capacity(disk, SCSI_CDB12, 0x12345, 2048, true);
    capacity(disk, SCSI_CDB12, 0xfffffffeULL, 512, true);
    capacity(disk, SCSI_CDB12, 0xffffffffULL, 512, false);
    capacity(disk, SCSI_CDB16, 0, 2048, true);
    capacity(disk, SCSI_CDB16, 0x123456789ULL, 4096, true);
    capacity(disk, SCSI_CDB16, uint64_t(-1), 2048, false);
    capacity(disk, SCSI_CDB16, uint64_t(-2), 512, false);
    capacity(disk, SCSI_CDB16, uint64_t(-1) / 512 - 1, 512, true);
    capacity(disk, SCSI_CDB16, uint64_t(-1) / 512, 512, false);
    capacity(disk, SCSI_CDB12, 10, 0, false);
    capacity(disk, SCSI_CDB12, 10, 256, false);
    capacity(disk, SCSI_CDB12, 10, 513, false);
    capacity(disk, SCSI_CDB12, 10, 131072, false);
    capacity(disk, 0, 10, 2048, false);
    scsi_parse_capacity(nullptr, nullptr);
    disk.max_lba = 10; disk.block_size = 2048;
    scsi_parse_capacity(&disk, nullptr); assert(!disk.max_lba && !disk.block_size);
    request(SCSI_CDB12); request(SCSI_CDB16);
    runtime_fis(false); runtime_fis(true);

    hba_port port{}; ahci_hba controller{};
    disk.port = &port; disk.hba = &controller; disk.ops.submit = submit; hbaDevice[0] = &disk;
    capacity(disk, SCSI_CDB12, 999, 2048, true);
    uint8_t buffer[2048]{};
    assert(ahci_read(0, buffer, 1, 999) == 1 && submitted == 1 && observed_lba == 999 && observed_bytes == 2048);
    assert(ahci_read(0, buffer, 1, 1000) == 0 && submitted == 1);
    assert(ahci_read(0, buffer, 2, 999) == 0 && submitted == 1);
    // The registered byte count now agrees exactly with EFI LastBlock + 1.
    assert(disk.max_lba * disk.block_size == 1000ULL * 2048);
    puts("AHCI actual READ CAPACITY count/overflow/CDB allocation and last-block I/O passed");
}
