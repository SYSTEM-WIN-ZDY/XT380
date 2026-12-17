// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <thread>
#include <functional>
#include "../OpenXJ380/driver/nvme/driver.cpp"

static std::unordered_map<void *, size_t> allocations;
static unsigned fail_allocation_at;
static unsigned allocation_attempts;
static bool have_task = true, refuse_mutex;
static unsigned allocation_page_limit = 128;
static uint8_t identify_mdts = 5;
static std::vector<uint32_t> io_lengths;
static uint64_t clock_now;
static uint64_t clock_step = 1000000;
static NVME_CONTROLLER *active;
static bool stop_works = true;
static bool complete_commands = true;
static unsigned deferred_polls;
static unsigned poll_count;
static bool fatal_during_wait;
static uint16_t next_status;
static bool invalid_cid;
static bool invalid_qid;
static bool invalid_head;
static bool fatal_on_completion;
static unsigned command_count;
static unsigned fail_command;
static unsigned flush_count;
static uint32_t seen_tail;
static uint32_t expected_nsid = 17;
static std::vector<uint8_t> volatile_data(2 * 1024 * 1024);
static std::vector<uint8_t> durable_data(2 * 1024 * 1024);
static constexpr uint64_t init_bar = 0x120000000ULL;
static uint8_t *init_mmio;
static bool probing;
static uint16_t init_admin_head;
static uint16_t init_completion_tail;
static uint16_t init_completion_phase;
static unsigned init_map_calls;
static unsigned init_commands;
static device_t registered_device;
static pci_device_t source_controller;
pci_device_t *pci_devices[PCI_DEVICE_MAX] = {&source_controller};
static unsigned source_registrations;
uint32_t get_pci_num() { return 1; }
int block_source_register(uint32_t device, const BlockSourceHardware &hardware)
{
    assert(device == 1 && hardware.controller == &source_controller);
    assert(hardware.transport == XJ_INSTALLER_SOURCE_NVME && hardware.nvme_namespace == 1);
    assert(hardware.block_size == 512 && hardware.bytes == 1024 * 512 && !hardware.read_only);
    ++source_registrations;
    return 0;
}

static_assert(offsetof(NVME_CAPABILITY, CST) == 0x1c, "NVMe status register layout");
static_assert(offsetof(NVME_IDENTIFY_CONTROLLER, MDTS) == 77, "Identify Controller MDTS layout");
static_assert(offsetof(NVME_IDENTIFY_CONTROLLER, NNAM) == 516, "Identify Controller NN layout");
static_assert(offsetof(NVME_IDENTIFY_NAMESPACE, LBAF) == 128, "Identify Namespace LBAF layout");

void write_serial_fmt(const char *, ...) {}
void write_serial_string(const char *) {}
void *get_current_task() { return have_task ? reinterpret_cast<void *>(1) : nullptr; }
void mutex_create(mutex_t *, bool) {}
int mutex_lock(mutex_t *m) { if (refuse_mutex) return -EINTR; m->lock.lock(); return 0; }
int mutex_unlock(mutex_t *m) { m->lock.unlock(); return 0; }

// Deliberately use distinct bus and host addresses, including for PRP lists.
static constexpr uint64_t dma_offset = 1ULL << 40;

uint64_t alloc_frames(size_t count)
{
    ++allocation_attempts;
    if (count > allocation_page_limit) return 0;
    if (fail_allocation_at && !--fail_allocation_at) return 0;
    void *result = std::aligned_alloc(4096, count * 4096);
    if (result) { std::memset(result, 0xa5, count * 4096); allocations[result] = count; }
    return virt_to_phys(reinterpret_cast<uint64_t>(result));
}
void free_frames(uint64_t value, size_t count)
{
    void *pointer = reinterpret_cast<void *>(phys_to_virt(value));
    assert(allocations.count(pointer) && allocations[pointer] == count);
    allocations.erase(pointer);
    std::free(pointer);
}
uint64_t phys_to_virt(uint64_t value)
{
    // The firmware HHDM is deliberately unavailable as a 4 KiB MMIO alias.
    assert(value != init_bar);
    assert(value >= dma_offset);
    return value - dma_offset;
}
uint64_t driver_phys_to_virt(uint64_t value)
{
    assert(probing && value == init_bar);
    return reinterpret_cast<uint64_t>(init_mmio);
}
uint64_t virt_to_phys(uint64_t value) { return value ? value + dma_offset : 0; }
uint64_t get_current_directory() { return 0; }
uint64_t translate_address(uint64_t, uint64_t value)
{
    assert(probing); // Only admin Identify still walks the current page tables.
    return virt_to_phys(value);
}
void page_map_range(uint64_t, uint64_t address, uint64_t physical, uint64_t bytes, uint64_t flags)
{
    assert(probing && bytes && physical >= init_bar);
    assert(address == reinterpret_cast<uint64_t>(init_mmio) + physical - init_bar);
    assert(physical - init_bar + bytes <= 8192);
    assert((flags & 0x1b) == 0x1b); // Present, writable, PWT and PCD.
    ++init_map_calls;
}
int regist_durable_block_device(void *, device_t device)
{
    assert(device.type == DEVICE_BLOCK && device.read && device.write && device.ioctl);
    registered_device = device;
    source_controller.class_code = 0x010802;
    source_controller.bars[0].address = init_bar;
    source_controller.bars[0].size = 8192;
    registered_device.vdiskid = 1;
    return 1;
}
device_t *get_device(size_t id)
{
    static device_t device = {};
    device.vdiskid = 3;
    device.write = nvme_write;
    return id == 3 && NV_MAP[id] ? &device : nullptr;
}
char *LeadingWhitespace(char *start, char *) { return start; }

static void emulate_initialization()
{
    auto *cap = reinterpret_cast<NVME_CAPABILITY *>(init_mmio);
    cap->CST = cap->CC & 1U;
    if (!cap->CST || !cap->ASQ || !cap->ACQ) return;
    unsigned stride = 4U << ((cap->CAP >> 32) & 15U);
    unsigned tail = *reinterpret_cast<uint32_t *>(init_mmio + 0x1000);
    if (tail == init_admin_head) return;
    auto *sq = reinterpret_cast<NVME_SUBMISSION_QUEUE_ENTRY *>(phys_to_virt(cap->ASQ));
    const auto &command = sq[init_admin_head];
    assert(allocations.count(sq));
    auto *data = reinterpret_cast<void *>(phys_to_virt(command.DATA[0]));
    assert(allocations.count(data));
    switch (command.CDW0 & 0xffU)
    {
    case 6:
        if (command.CDWA == 1)
        {
            assert(!command.NSID);
            auto *identity = static_cast<NVME_IDENTIFY_CONTROLLER *>(data);
            identity->MDTS = identify_mdts;
            identity->NNAM = 1;
            std::memcpy(identity->SERN, "unit serial", 11);
            std::memcpy(identity->MODN, "unit model", 10);
        }
        else
        {
            assert(command.CDWA == 0 && command.NSID == 1);
            auto *identity = static_cast<NVME_IDENTIFY_NAMESPACE *>(data);
            identity->SIZE = identity->CAPA = 1024;
            identity->LBAF[0].DS = 9;
        }
        break;
    case 5:
        assert((command.CDWA & 0xffffU) == 1 && command.CDWB == 1);
        break;
    case 1:
        assert((command.CDWA & 0xffffU) == 1 && command.CDWB == 0x10001U);
        break;
    default:
        assert(false);
    }
    ++init_commands;
    init_admin_head = tail;
    auto *cq = reinterpret_cast<NVME_COMPLETION_QUEUE_ENTRY *>(phys_to_virt(cap->ACQ));
    auto &completion = cq[init_completion_tail];
    completion.QHD = tail;
    completion.QID = 0;
    completion.CID = command.CDW0 >> 16;
    completion.STS = init_completion_phase;
    if (++init_completion_tail == ((cap->AQA >> 16) & 0xfffU) + 1)
    {
        init_completion_tail = 0;
        init_completion_phase ^= 1;
    }
    assert(*reinterpret_cast<uint32_t *>(init_mmio + 0x1000 + stride) == init_completion_tail - 1U);
}

static void *check_dma_pages(const NVME_SUBMISSION_QUEUE_ENTRY &command, size_t bytes)
{
    const size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    auto *data = reinterpret_cast<void *>(phys_to_virt(command.DATA[0]));
    assert(!(command.DATA[0] % PAGE_SIZE) && allocations.at(data) >= pages && allocations.at(data) <= 128);
    if (pages == 1)
        assert(command.DATA[1] == 0);
    else if (pages == 2)
        assert(command.DATA[1] == command.DATA[0] + PAGE_SIZE);
    else
    {
        auto *list = reinterpret_cast<uint64_t *>(phys_to_virt(command.DATA[1]));
        assert(!(command.DATA[1] % PAGE_SIZE) && allocations.at(list) == 1);
        assert((pages - 1) * sizeof(*list) <= PAGE_SIZE);
        for (size_t page = 1; page < pages; ++page)
            assert(list[page - 1] == command.DATA[0] + page * PAGE_SIZE);
    }
    return data;
}

static void emulate()
{
    if (probing) { emulate_initialization(); return; }
    if (!active) return;
    if (!active->CAP->CC && stop_works) active->CAP->CST &= ~1U;
    NVME_SUBMISSION_QUEUE &sq = active->ISQ;
    if (!sq.COM.DBL || *sq.COM.DBL == seen_tail) return;
    if (!complete_commands) return;
    seen_tail = *sq.COM.DBL;
    uint16_t slot = (seen_tail + sq.COM.MSK) % (sq.COM.MSK + 1);
    NVME_SUBMISSION_QUEUE_ENTRY &command = sq.SQE[slot];
    ++command_count;
    if (command_count == fail_command) next_status = 2;
    assert(command.NSID == expected_nsid);
    assert((command.CDW0 & 0xffffU) <= 2);
    if ((command.CDW0 & 0xff) == 0)
    {
        assert(!command.CDW2 && !command.CDW3 && !command.META && !command.DATA[0] && !command.DATA[1]);
        assert(!command.CDWA && !command.CDWB && !command.CDWC && !command.CDWD && !command.CDWE && !command.CDWF);
        if (!(next_status & 0xffeU)) durable_data = volatile_data;
        ++flush_count;
    }
    else
    {
        assert(!(command.CDWC & 0xffff0000U)); // No LR bit masquerading as FUA.
        auto *ns = NV_MAP[expected_nsid == 1 ? 1 : 3];
        assert(ns && ns->CTRL == active && command.CDWC + 1 <= ns->MXRS);
        uint32_t bytes = (command.CDWC + 1) * ns->BSZ;
        assert(bytes <= ((command.CDW0 & 0xff) == 1 ? 128U : 512U) * 1024);
        io_lengths.push_back(bytes);
        uint64_t lba = command.CDWA | uint64_t(command.CDWB) << 32;
        assert(lba * ns->BSZ + bytes <= volatile_data.size());
        void *dma = check_dma_pages(command, bytes);
        if (have_task) assert(!nvme_idle_dma.data && !nvme_idle_dma.prp.A);
        if ((command.CDW0 & 0xff) == 2)
            for (size_t i = 0; i < bytes; ++i) assert(!static_cast<uint8_t *>(dma)[i]);
        if (!(next_status & 0xffeU))
        {
            if ((command.CDW0 & 0xff) == 1)
                std::memcpy(volatile_data.data() + lba * ns->BSZ, dma, bytes);
            else std::memcpy(dma, volatile_data.data() + lba * ns->BSZ, bytes);
        }
    }
    NVME_COMPLETION_QUEUE &cq = *sq.ICQ;
    // A controller cannot post another completion if the ring is full.
    assert((cq.COM.HAD + 1U) % (cq.COM.MSK + 1U) != *cq.COM.DBL);
    NVME_COMPLETION_QUEUE_ENTRY &completion = cq.CQE[cq.COM.HAD];
    completion.QHD = invalid_head ? sq.COM.MSK + 1 : sq.COM.TAL;
    completion.CID = (command.CDW0 >> 16) + (invalid_cid ? 1 : 0);
    completion.QID = sq.COM.ID + (invalid_qid ? 1 : 0);
    completion.STS = next_status | cq.COM.PHA;
    if (fatal_on_completion) active->CAP->CST |= 2;
}
void cpu_relax()
{
    ++poll_count;
    if (deferred_polls && !--deferred_polls)
    {
        if (fatal_during_wait) active->CAP->CST |= 2;
        else complete_commands = true;
    }
    emulate();
}
uint64_t nanoTime() { clock_now += clock_step; emulate(); return clock_now; }

static void release_idle()
{
    NVMEOperation operation;
    assert(operation.serialized());
    release_transfer_buffer(nvme_idle_dma);
}

struct Fixture
{
    NVME_CAPABILITY cap = {};
    NVME_CONTROLLER controller = {};
    NVME_NAMESPACE ns = {};
    NVME_SUBMISSION_QUEUE_ENTRY submissions[4] = {};
    NVME_COMPLETION_QUEUE_ENTRY completions[4] = {};
    uint32_t sq_doorbell = 0;
    uint32_t cq_doorbell = 0;
    device_t device = {};
    Fixture()
    {
        assert(allocations.empty());
        clock_now = 0; clock_step = 1000000; seen_tail = 0;
        stop_works = complete_commands = true;
        deferred_polls = poll_count = fail_allocation_at = 0;
        fatal_during_wait = false;
        invalid_cid = invalid_qid = invalid_head = fatal_on_completion = false;
        next_status = command_count = flush_count = fail_command = 0;
        expected_nsid = 17;
        allocation_page_limit = 128;
        io_lengths.clear();
        std::fill(volatile_data.begin(), volatile_data.end(), 0);
        std::fill(durable_data.begin(), durable_data.end(), 0);
        controller.CAP = &cap; controller.WTO = 1;
        cap.CC = cap.CST = 1;
        controller.ISQ.COM.CTR = &controller;
        controller.ISQ.COM.ID = 1;
        controller.ISQ.COM.MSK = 3;
        controller.ISQ.COM.DBL = &sq_doorbell;
        controller.ISQ.SQE = submissions;
        controller.ISQ.ICQ = &controller.ICQ;
        controller.ICQ.COM.CTR = &controller;
        controller.ICQ.COM.ID = 1;
        controller.ICQ.COM.MSK = 3;
        controller.ICQ.COM.PHA = 1;
        controller.ICQ.COM.DBL = &cq_doorbell;
        controller.ICQ.CQE = completions;
        ns.CTRL = &controller; ns.NSID = 17; ns.BSZ = 512; ns.NLBA = 1024; ns.MXRS = (uint32_t)-1;
        NV_MAP[3] = &ns; device.vdiskid = 3;
        if (!nvme_lock_ready) { mutex_create(&nvme_operate_lock, false); nvme_lock_ready = true; }
        active = &controller;
    }
    ~Fixture()
    {
        // The test tears the emulated controller down before releasing any
        // intentionally pinned DMA allocations from the unquiesced case.
        cap.CST = 0; cap.CC = 0; active = nullptr; NV_MAP[3] = nullptr;
        release_idle();
        assert(allocations.empty() || (controller.FAILED && !controller.DMA_STOPPED));
        while (!allocations.empty())
        {
            auto it = allocations.begin();
            free_frames(virt_to_phys(reinterpret_cast<uint64_t>(it->first)), it->second);
        }
    }
};

static void initialization_test()
{
    assert(allocations.empty());
    init_mmio = static_cast<uint8_t *>(std::aligned_alloc(4096, 8192));
    assert(init_mmio);
    probing = true;
    auto *cap = reinterpret_cast<NVME_CAPABILITY *>(init_mmio);
    for (uint8_t mdts : {0, 4, 5, 7, 8})
    {
        identify_mdts = mdts;
        unsigned doorbell_shift = mdts == 5 ? 3 : 0;
        std::memset(init_mmio, 0, 8192);
        cap->CAP = (1ULL << 37) | (uint64_t(doorbell_shift) << 32) | (1ULL << 24) | 255;
        init_map_calls = init_commands = init_admin_head = init_completion_tail = 0;
        init_completion_phase = 1;
        probing = true;
        unsigned registrations_before = source_registrations;
        auto *controller = nvme_driver_init(init_bar, 8192);
        assert(source_registrations == registrations_before + 1);
        assert(controller && init_map_calls == 2 && init_commands == 4);
        assert(controller->DST == 4U << doorbell_shift);
        assert(std::strcmp(registered_device.drive_name, "nvme1") == 0);
        assert(registered_device.ioctl && registered_device.sector_size == 512 && registered_device.size == 512 * 1024);
        const unsigned maximum = !mdts || mdts >= 7 ? 512 * 1024 : PAGE_SIZE << mdts;
        assert(NV_MAP[1] && NV_MAP[1]->NSID == 1 && NV_MAP[1]->MXRS == maximum / 512);
        assert(registered_device.max_size == maximum);
        probing = false;
        active = controller;
        seen_tail = 0;
        expected_nsid = 1;
        char bytes[512];
        std::memset(bytes, 0x3e, sizeof(bytes));
        assert(nvme_write(1, bytes, 1, 7) == 1);
        assert(registered_device.ioctl(&registered_device, IOBLKSYNC, nullptr) == 0);
        std::memset(bytes, 0, sizeof(bytes));
        assert(nvme_read(1, bytes, 1, 7) == 1 && bytes[0] == 0x3e && durable_data[7 * 512] == 0x3e);
        release_idle();
        failed_nvme(controller);
        std::free(NV_MAP[1]);
        NV_MAP[1] = nullptr;
        std::free(controller);
        active = nullptr;
        assert(allocations.empty());
    }
    probing = true;
    std::memset(init_mmio, 0, 8192);
    cap->CAP = (1ULL << 37) | (12ULL << 32) | 255;
    init_map_calls = 0;
    assert(!nvme_driver_init(init_bar, 8192) && init_map_calls == 1 && allocations.empty());
    cap->CAP = (1ULL << 37) | (1ULL << 48) | 255;
    assert(!nvme_driver_init(init_bar, 8192) && allocations.empty());
    assert(!nvme_driver_init(init_bar + 1, 8192));
    probing = false;
    std::free(init_mmio);
    init_mmio = nullptr;
}

static void reuse_test()
{
    Fixture f;
    auto *buffer = &nvme_idle_dma;
    std::vector<uint8_t> input(128 * 1024, 0xb4), output(input.size());
    const unsigned before = allocation_attempts;
    assert(nvme_write(3, input.data(), 256, 1) == 256);
    assert(buffer->data && buffer->capacity == input.size() && buffer->prp.A);
    void *saved = buffer->data;
    void *list = buffer->prp.A;
    fail_allocation_at = 1;
    for (unsigned count : {256U, 8U, 1U, 16U, 9U, 17U, 24U, 255U, 256U})
    {
        assert(nvme_read(3, output.data(), count, 1) == count);
        assert(!std::memcmp(input.data(), output.data(), count * 512));
        assert(nvme_write(3, output.data(), count, 1) == count);
        assert(buffer->data == saved && buffer->prp.A == list);
    }
    assert(allocation_attempts == before + 2 && fail_allocation_at == 1);
    fail_allocation_at = 0;
    unsigned commands = command_count;
    refuse_mutex = true;
    assert(!nvme_read(3, output.data(), 1, 1));
    refuse_mutex = false;
    assert(command_count == commands && nvme_idle_dma.data == saved);
    have_task = false;
    assert(nvme_read(3, output.data(), 17, 1) == 17);
    have_task = true;
    assert(buffer->data == saved && buffer->prp.A == list && allocations.size() == 2);
    assert(allocation_attempts == before + 4);
    f.ns.MXRS = 8;
    assert(nvme_read(3, output.data(), 24, 1) == 24 && command_count == commands + 4);
    f.ns.MXRS = 256;
    std::vector<uint8_t> other(input.size(), 0x37);
    assert(nvme_write(3, other.data(), 256, 300) == 256);
    auto check = [](unsigned lba, const std::vector<uint8_t> &expected) {
        std::vector<uint8_t> result(expected.size());
        for (unsigned i = 0; i < 100; ++i)
            assert(nvme_read(3, result.data(), 256, lba) == 256 && result == expected);
    };
    std::thread first(check, 1, std::cref(input)), second(check, 300, std::cref(other));
    first.join();
    second.join();
    assert(allocation_attempts == before + 4);
    next_status = 2;
    output.assign(input.size(), 0xac);
    assert(nvme_read(3, output.data(), 256, 1) == 0 && !f.controller.FAILED);
    for (auto byte : output) assert(byte == 0xac);
    assert(!buffer->data && allocations.empty());
    next_status = 0;
    assert(nvme_read(3, output.data(), 1, 1) == 1);
    assert(buffer->capacity == PAGE_SIZE && !buffer->prp.A);
    fail_allocation_at = 2;
    assert(!nvme_read(3, output.data(), 256, 1));
    assert(!buffer->data && allocations.empty() && !f.controller.FAILED);
    assert(nvme_read(3, output.data(), 256, 1) == 256);
    assert(output == input);

    // Crash reporting reserves a separate page even with a warm normal queue.
    BlockExtent extent = {};
    extent.physical_device = 3;
    WsodDiskTarget emergency = {};
    assert(!nvme_wsod_prepare(extent, &emergency));
    assert(emergency.buffer != buffer->data && emergency.buffer != buffer->prp.A);
    assert(allocations.at(emergency.buffer) == 1 && allocations.size() == 3);
    free_frames(emergency.physical_buffer, 1);
}

static void wide_read_test()
{
    constexpr uint32_t wide = 512 * 1024, ordinary = 128 * 1024;
    for (unsigned sector : {512U, 1024U, 2048U, 4096U})
    {
        Fixture f;
        f.ns.BSZ = sector;
        f.ns.NLBA = volatile_data.size() / sector;
        const uint32_t count = 2 * wide / sector + 1;
        std::vector<uint8_t> input(count * sector + 1), output(input.size());
        for (size_t i = 1; i < input.size(); ++i) input[i] = uint8_t(i ^ (i >> 11) ^ (i >> 17));
        assert(nvme_write(3, input.data() + 1, count, 3) == count);
        assert(io_lengths.size() == 9 && io_lengths.back() == sector);
        for (unsigned i = 0; i < 8; ++i) assert(io_lengths[i] == ordinary);
        io_lengths.clear();
        assert(nvme_read(3, output.data() + 1, count, 3) == count && input == output);
        assert((io_lengths == std::vector<uint32_t>{wide, wide, sector}));
        const unsigned attempts = allocation_attempts;
        // The large PRP list must not be submitted for one- or two-page
        // prefixes. The emulated controller checks both short encodings.
        for (uint32_t bytes : {4096U, 8192U, 12288U, ordinary, wide})
        {
            assert(nvme_read(3, output.data() + 1, bytes / sector, 3) == bytes / sector);
            assert(!std::memcmp(input.data(), output.data(), bytes + 1));
        }
        assert(allocation_attempts == attempts);
        f.ns.MXRS = 64 * 1024 / sector;
        io_lengths.clear();
        assert(nvme_read(3, output.data() + 1, wide / sector, 3) == wide / sector);
        assert(io_lengths == std::vector<uint32_t>(8, 64 * 1024));
    }
}

static void wide_allocation_failure_test()
{
    // Fail the data allocation, the PRP allocation, then every allocation
    // larger than 64 KiB. Never reattempt a large allocation in the same read.
    for (unsigned failure : {1U, 2U, 0U})
    {
        Fixture f;
        f.ns.NLBA = volatile_data.size() / 512;
        if (!failure) allocation_page_limit = 16;
        fail_allocation_at = failure;
        const unsigned attempts = allocation_attempts;
        const unsigned sectors = 2049;
        std::vector<uint8_t> output(sectors * 512);
        for (size_t i = 0; i < output.size(); ++i) volatile_data[i] = uint8_t(i >> 12);
        assert(nvme_read(3, output.data(), sectors, 0) == sectors);
        assert(!std::memcmp(output.data(), volatile_data.data(), output.size()));
        const unsigned size = (failure ? 128 : 64) * 1024;
        assert(io_lengths.size() == 1024 * 1024 / size + 1 && io_lengths.back() == 512);
        for (unsigned i = 0; i + 1 < io_lengths.size(); ++i) assert(io_lengths[i] == size);
        assert(allocation_attempts == attempts + (failure == 1 ? 3 : 4));
        assert(!f.controller.FAILED && !f.controller.WRITE_FAILED);
        allocation_page_limit = 128;
        assert(nvme_read(3, output.data(), 1024, 0) == 1024 && io_lengths.back() == 512 * 1024);
    }
    Fixture f;
    std::vector<uint8_t> output(512 * 1024, 0x42);
    allocation_page_limit = 0;
    assert(!nvme_read(3, output.data(), 1024, 0) && !command_count && allocations.empty());
    assert(!f.controller.FAILED && !nvme_idle_dma.data && output.front() == 0x42);
    allocation_page_limit = 128;
    next_status = 2;
    assert(!nvme_read(3, output.data(), 1024, 0) && command_count == 1 && allocations.empty());
    assert(output.front() == 0x42 && output.back() == 0x42);
}

static void partial_completion_test()
{
    for (bool write : {false, true})
    {
        Fixture f;
        f.ns.NLBA = volatile_data.size() / 512;
        const unsigned prefix = (write ? 128 : 512) * 1024;
        std::vector<uint8_t> data(2 * prefix + 512, 0x72);
        std::fill(volatile_data.begin(), volatile_data.end(), 0x63);
        fail_command = 2;
        assert(NVMETransfer(&f.ns, data.data(), 0, data.size() / 512, write) == prefix / 512);
        assert(command_count == 2 && allocations.empty() && !nvme_idle_dma.data);
        assert(!f.controller.FAILED && f.controller.WRITE_FAILED == write);
        const auto &target = write ? volatile_data : data;
        for (size_t i = 0; i < prefix; ++i) assert(target[i] == (write ? 0x72 : 0x63));
        for (size_t i = prefix; i < data.size(); ++i) assert(target[i] == (write ? 0x63 : 0x72));
    }
}

static void warm_timeout_test()
{
    for (bool stops : {false, true})
    {
        Fixture f;
        std::vector<uint8_t> bytes(512 * 1024);
        assert(nvme_read(3, bytes.data(), 1024, 0) == 1024);
        std::fill(bytes.begin(), bytes.end(), 0x35);
        void *saved = nvme_idle_dma.data;
        void *list = nvme_idle_dma.prp.A;
        complete_commands = false;
        stop_works = stops;
        clock_step = 1000000000;
        assert(!nvme_read(3, bytes.data(), 1024, 0) && f.controller.FAILED && f.controller.DMA_STOPPED == stops);
        assert(!nvme_idle_dma.data && !nvme_idle_dma.prp.A && allocations.empty() == stops);
        if (!stops)
        {
            assert(allocations.at(saved) == 128 && allocations.at(list) == 1);
            assert(check_dma_pages(f.submissions[1], bytes.size()) == saved);
            std::memset(saved, 0xdd, bytes.size());
            assert(bytes[0] == 0x35 && !nvme_read(3, bytes.data(), 1, 0));
        }
    }
}

static void completion_batch_test()
{
    for (unsigned depth : {2U, 4U, 31U, 32U, 35U, 256U})
    {
        Fixture f;
        std::vector<NVME_COMPLETION_QUEUE_ENTRY> entries(depth);
        auto &cq = f.controller.ICQ;
        cq.CQE = entries.data();
        cq.COM.MSK = depth - 1;
        for (unsigned i = 1; i <= depth * 3 + 1; ++i)
        {
            assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == 0);
            unsigned head = i % depth;
            assert(cq.COM.HAD == head && cq.COM.PHA == (1U ^ ((i / depth) & 1U)));
            assert(f.cq_doorbell == (depth < 32 ? head : head - head % 16));
            assert(flush_count == i);
        }
        next_status = 2;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == -EIO);
        assert(f.cq_doorbell == cq.COM.HAD && f.controller.WRITE_FAILED);
    }
    for (unsigned delay : {255U, 256U, 2047U, 2048U, 2049U})
    {
        Fixture f;
        NVME_COMPLETION_QUEUE_ENTRY entries[32] = {};
        f.controller.ICQ.CQE = entries;
        f.controller.ICQ.COM.MSK = 31;
        complete_commands = false;
        deferred_polls = delay;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == 0);
        assert(poll_count == delay && clock_now == (1 + delay / 256) * clock_step);
    }
    for (bool fatal : {false, true})
    {
        Fixture f;
        NVME_COMPLETION_QUEUE_ENTRY entries[32] = {};
        f.controller.ICQ.CQE = entries;
        f.controller.ICQ.COM.MSK = 31;
        complete_commands = false;
        fatal_during_wait = fatal;
        deferred_polls = fatal ? 3 : 0;
        clock_step = 1000000000;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == -EIO);
        assert(poll_count == (fatal ? 2048U : 30U * 256U));
        assert(f.controller.FAILED && f.controller.DMA_STOPPED && !command_count);
    }
}

int main()
{
    completion_batch_test();
    reuse_test();
    wide_read_test();
    wide_allocation_failure_test();
    partial_completion_test();
    warm_timeout_test();
    for (unsigned sectors : {1U, 8U, 9U, 16U, 17U, 255U, 256U})
    {
        Fixture f;
        std::vector<uint8_t> input(512 * sectors + 1), output(input.size());
        for (size_t i = 1; i < input.size(); ++i) input[i] = (i + i / PAGE_SIZE) & 255;
        // The caller's virtual buffer is unaligned. DMA must still cover
        // precisely the owned frames, including any final partial page.
        assert(nvme_write(3, input.data() + 1, sectors, 3) == sectors);
        assert(nvme_read(3, output.data() + 1, sectors, 3) == sectors);
        release_idle();
        assert(command_count == 2 && input == output && allocations.empty());
    }
    for (unsigned failure : {1U, 2U})
    {
        Fixture f;
        std::vector<uint8_t> bytes(17 * 512);
        fail_allocation_at = failure;
        assert(nvme_read(3, bytes.data(), 17, 1) == 0);
        assert(!fail_allocation_at && !command_count && allocations.empty());
        assert(nvme_read(3, bytes.data(), 17, 1) == 17);
        release_idle();
        assert(allocations.empty());
    }
    {
        Fixture f;
        std::vector<uint8_t> bytes(257 * 512);
        for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = (i * 31 + 7) & 255;
        assert(nvme_write(3, bytes.data(), 257, 1) == 257);
        assert(command_count == 2 && !flush_count && durable_data[512] == 0);
        assert((io_lengths == std::vector<uint32_t>{128 * 1024, 512}));
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == 0);
        assert(flush_count == 1 && durable_data[512] == 7);
        std::vector<uint8_t> readback(bytes.size());
        assert(nvme_read(3, readback.data(), 257, 1) == 257 && bytes == readback);
        release_idle();
        assert(allocations.empty());
        for (unsigned i = 0; i < 16; ++i) assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == 0);
        assert(flush_count == 17 && !f.controller.FAILED);
    }
    for (uint16_t error : {uint16_t(2), uint16_t(1 << 9), uint16_t(3 << 9)})
    {
        Fixture f;
        next_status = error;
        char bytes[512] = {};
        assert(nvme_write(3, bytes, 1, 0) == 0);
        assert(f.controller.WRITE_FAILED && !f.controller.FAILED && allocations.empty());
        unsigned old_commands = command_count;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == -EIO);
        assert(nvme_write(3, bytes, 1, 0) == 0 && command_count == old_commands);
    }
    {
        Fixture f; next_status = 1 << 9;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == -EIO && f.controller.WRITE_FAILED);
    }
    for (unsigned delay : {1U, 7U, 129U, 255U, 256U, 257U, 512U, 513U})
    {
        Fixture f;
        complete_commands = false;
        deferred_polls = delay;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == 0);
        assert(!deferred_polls && flush_count == 1 && !f.controller.FAILED);
        // Check the DMA phase every spin, batching only status and time reads.
        assert(poll_count == delay);
        assert(clock_now == (1 + delay / 256) * clock_step);
    }
    {
        Fixture f;
        complete_commands = false;
        fatal_during_wait = true;
        deferred_polls = 3;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == -EIO);
        assert(!deferred_polls && !command_count && f.controller.FAILED && f.controller.DMA_STOPPED);
        assert(poll_count == 256 && clock_now < kCommandTimeoutNs);
    }
    for (bool quiesces : {false, true})
    {
        for (unsigned sectors : {1U, 9U, 17U})
        {
            Fixture f;
            complete_commands = false; stop_works = quiesces; clock_step = 1000000000;
            char bytes[17 * 512] = {};
            assert(nvme_write(3, bytes, sectors, 0) == 0 && f.controller.FAILED);
            assert(f.controller.DMA_STOPPED == quiesces);
            assert(allocations.empty() == quiesces);
            assert(poll_count == 30 * 256);
            if (!quiesces)
            {
                // Late hardware DMA still targets owned, pinned memory, never the
                // caller's stack buffer, and is safe under AddressSanitizer.
                void *retained = check_dma_pages(f.submissions[0], sectors * 512);
                assert(retained != bytes && allocations.size() == (sectors > 16 ? 2U : 1U));
                std::memset(retained, 0x44, sectors * 512);
                assert(bytes[0] == 0);
            }
            assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == -EIO);
        }
    }
    for (unsigned bad = 0; bad < 3; ++bad)
    {
        Fixture f; invalid_cid = bad == 0; invalid_qid = bad == 1; invalid_head = bad == 2;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == -EIO);
        assert(f.controller.FAILED && f.controller.DMA_STOPPED);
    }
    {
        Fixture f;
        f.cap.CST = 3;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == -EIO);
        assert(f.controller.FAILED && f.controller.DMA_STOPPED && !command_count);
    }
    {
        Fixture f; fatal_on_completion = true;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == -EIO);
        assert(f.controller.FAILED && f.controller.DMA_STOPPED && command_count == 1);
    }
    {
        Fixture f;
        f.controller.ISQ.COM.TAL = 3;
        assert(nvme_ioctl(&f.device, IOBLKSYNC, nullptr) == -EIO);
        assert(f.controller.FAILED && !command_count);
    }
    {
        Fixture f;
        clock_step = 1000000000;
        f.cap.CST = 0;
        assert(NVMEWaitingRDY(&f.controller, 1) == -ETIMEDOUT);
        f.cap.CST = 3;
        assert(NVMEWaitingRDY(&f.controller, 1) == -EIO);
        assert(nvme_ioctl(&f.device, 0xdead, nullptr) == -EOPNOTSUPP);
        assert(nvme_ioctl(nullptr, IOBLKSYNC, nullptr) == -ENODEV);
        char bytes[512] = {};
        assert(nvme_read(-1, bytes, 1, 0) == 0);
        assert(nvme_read(3, bytes, 2, 1023) == 0);
    }
    initialization_test();
    std::puts("NVMe init/MMIO, real flush, status, queue wrap, deadline, offline and DMA lifetime tests passed");
}
