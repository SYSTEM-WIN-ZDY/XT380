// Drive the production native completion and quiesce paths with independent
// device-owned FIFO/header updates. No port I/O or software rendering runs here.
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define private public
#include "../kmod/gpu/svga/vmware_svga.h"
#undef private

void write_serial_fmt(const char *, ...) {}

namespace {
gpu::VmwareSvga *model{};
uint32_t         control_status = 1, submissions, controls;
uint64_t         clock_ns;
uint64_t         command_high;

void *address(uint64_t physical)
{
    for (const auto &buffer : {model->native_commands_, model->device_commands_, model->recovery_commands_})
        if (buffer.physical == physical) return buffer.data;
    assert(false);
    return nullptr;
}

struct Pending
{
    gpu::VmwareSvga           device;
    std::array<uint32_t, 256> fifo{};
    alignas(64) std::array<uint32_t, 32> header{};
    alignas(64) std::array<uint32_t, 32> control{}, recovery{};
    const G2DDriverFence ticket{73, 519};

    explicit Pending(uint32_t fence = 17)
    {
        fifo[4] = 1;
        assert(device.fifo_.initialize(fifo.data(), sizeof(fifo), 80) == G2D_OK);
        fifo[6]                   = fence - 1;
        device.native_commands_   = {0x800000, sizeof(header), header.data()};
        device.native_started_    = true;
        device.native_pending_    = true;
        device.healthy_           = true;
        device.pending_fence_     = fence;
        device.pending_ticket_    = ticket;
        header[2]                 = 901;
        header[5]                 = 32;
        header[6]                 = 0x800040;
        device.device_commands_   = {0x900000, sizeof(control), control.data()};
        device.recovery_commands_ = {0xa00000, sizeof(recovery), recovery.data()};
        device.command_id_ = device.submitted_id_ = 901;
        device.submitted_bytes_                   = 32;
        device.next_fence_                        = fence;
        model                                     = &device;
        control_status                            = 1;
        submissions = controls = 0;
        clock_ns               = 0;
    }

    void retained() const
    {
        assert(device.native_pending_ && device.native_started_);
        assert(device.native_commands_.data == header.data());
        assert(device.pending_fence_ && device.pending_ticket_.device_generation == ticket.device_generation &&
               device.pending_ticket_.sequence == ticket.sequence);
    }
};

void late_completion()
{
    for (uint32_t fence : {17U, 1U, 0xffffffffU})
    {
        Pending p(fence);
        assert(p.device.quiesce_pending() == G2D_BUSY);
        p.retained();
        // The GPU fence alone does not return the native DMA command buffer.
        p.fifo[6] = fence;
        assert(p.device.quiesce_pending() == G2D_BUSY);
        p.retained();
        // Header completion alone does not prove rendering has retired.
        p.header[0] = 1;
        p.fifo[6]   = fence - 1;
        assert(p.device.quiesce_pending() == G2D_BUSY);
        p.retained();
        const auto preserved = p.header;
        p.fifo[6]            = fence;
        assert(p.device.quiesce_pending() == G2D_OK);
        assert(!p.device.native_pending_ && !p.device.pending_fence_);
        assert(!p.device.pending_ticket_.device_generation && !p.device.pending_ticket_.sequence);
        assert(p.device.healthy_ && !p.device.native_fault_ && p.device.native_started_);
        assert(p.device.native_commands_.data == p.header.data() && p.header == preserved);
        // Observation is idempotent; DMA remains owned until the stop protocol.
        assert(p.device.quiesce_pending() == G2D_OK);
        assert(p.device.poll(p.ticket) == G2D_INVALID);
    }
}

void quarantine()
{
    for (uint32_t error : {2U, 3U, 4U, 5U, 6U, 7U, 19U})
    {
        Pending p;
        p.header[0]          = error;
        p.fifo[6]            = p.device.pending_fence_;
        const auto preserved = p.header;
        assert(p.device.quiesce_pending() == G2D_DEVICE_LOST);
        assert(p.device.native_fault_ && !p.device.healthy_);
        p.retained();
        assert(p.header == preserved && p.device.quiesce_pending() == G2D_DEVICE_LOST);
    }
    // A synchronous resource command timeout has an ambiguous CPU-side journal.
    // Its late header/fence cannot authorize replaying resource destruction.
    for (unsigned fault = 0; fault < 3; ++fault)
    {
        Pending p;
        p.header[0]            = 1;
        p.fifo[6]              = p.device.pending_fence_;
        p.device.native_fault_ = fault != 0;
        p.device.healthy_      = fault == 1;
        assert(p.device.quiesce_pending() == G2D_DEVICE_LOST);
        p.retained();
    }
    Pending corrupt;
    corrupt.device.pending_fence_ = 0;
    assert(corrupt.device.quiesce_pending() == G2D_DEVICE_LOST && corrupt.device.native_pending_);
    gpu::VmwareSvga idle;
    assert(idle.quiesce_pending() == G2D_OK);
}

void recover_render_error()
{
    for (bool header_first : {false, true})
        for (uint32_t old_fence : {17U, 0xffffffffU})
        {
            Pending p(old_fence);
            p.device.native_async_ = true;
            p.header[0]            = 3;
            p.header[1]            = 20;
            const auto preserved   = p.header;
            assert(p.device.poll(p.ticket) == G2D_DEVICE_LOST);
            assert(p.device.native_fault_ && !p.device.healthy());
            assert(p.device.quiesce_pending() == G2D_BUSY);
            p.retained();
            assert(p.header == preserved && controls == 1 && submissions == 1);
            const uint32_t recovery_fence = p.device.recovery_fence_;
            assert(recovery_fence && recovery_fence != old_fence);
            assert(p.recovery[16] == 30 && p.recovery[17] == recovery_fence);
            if (header_first)
                p.recovery[0] = 1;
            else
                p.fifo[6] = recovery_fence;
            assert(p.device.quiesce_pending() == G2D_BUSY);
            p.retained();
            assert(p.header == preserved && controls == 1 && submissions == 1);
            p.recovery[0] = 1;
            p.fifo[6]     = recovery_fence;
            assert(p.device.quiesce_pending() == G2D_OK);
            assert(p.device.healthy() && !p.device.native_pending_ && !p.device.native_fault_);
            assert(!p.device.recovery_started_ && !p.device.pending_fence_);
            assert(p.device.poll(p.ticket) == G2D_INVALID && p.header == preserved);
            assert(p.device.quiesce_pending() == G2D_OK && controls == 1 && submissions == 1);
        }
}

void reject_ambiguous_recovery()
{
    for (unsigned error = 0; error < 11; ++error)
    {
        Pending p;
        p.device.native_async_ = true;
        p.device.native_fault_ = true;
        p.device.healthy_      = false;
        p.header[0]            = 3;
        p.header[1]            = 20;
        if (error == 0) p.header[0] = 0; // Timeout without returned DMA ownership.
        if (error == 1) p.header[0] = 1; // A later success cannot erase a sticky protocol fault.
        if (error == 2) p.header[0] = 7;
        if (error == 3) p.device.native_async_ = false;
        if (error == 4) p.header[1] = 21;
        if (error == 5) p.header[1] = 24; // Not inside the caller's render stream.
        if (error == 6) ++p.header[2];
        if (error == 7) ++p.header[5];
        if (error == 8) ++p.header[6];
        if (error == 9) p.device.device_pending_ = true;
        if (error == 10) p.device.command_id_ = uint64_t(-1);
        const auto preserved = p.header;
        assert(p.device.quiesce_pending() == G2D_DEVICE_LOST);
        p.retained();
        assert(!p.device.healthy() && p.header == preserved && !controls && !submissions);
    }
    for (uint32_t status : {0U, 3U})
    {
        Pending p;
        p.device.native_async_ = true;
        p.header[0]            = 3;
        p.header[1]            = 20;
        control_status         = status;
        assert(p.device.poll(p.ticket) == G2D_DEVICE_LOST);
        const auto result = p.device.quiesce_pending();
        assert(result == (status ? G2D_DEVICE_LOST : G2D_TIMED_OUT));
        p.retained();
        assert(p.device.recovery_failed_ && controls == 1 && !submissions);
        assert(p.device.quiesce_pending() == G2D_DEVICE_LOST && controls == 1);
    }
    for (unsigned error = 0; error < 4; ++error)
    {
        Pending p;
        p.device.native_async_ = true;
        p.header[0]            = 3;
        p.header[1]            = 20;
        assert(p.device.poll(p.ticket) == G2D_DEVICE_LOST);
        assert(p.device.quiesce_pending() == G2D_BUSY);
        p.recovery[0] = 1;
        p.fifo[6]     = p.device.recovery_fence_;
        if (error == 0) p.recovery[0] = 3;
        if (error == 1) ++p.recovery[2];
        if (error == 2) ++p.recovery[5];
        if (error == 3) ++p.recovery[6];
        assert(p.device.quiesce_pending() == G2D_DEVICE_LOST);
        p.retained();
        assert(p.device.recovery_failed_ && !p.device.healthy());
    }
    for (bool header_complete : {false, true})
    {
        Pending p;
        p.device.native_async_ = true;
        p.header[0]            = 3;
        p.header[1]            = 20;
        assert(p.device.poll(p.ticket) == G2D_DEVICE_LOST);
        assert(p.device.quiesce_pending() == G2D_BUSY);
        p.recovery[0]  = header_complete ? 1 : 0;
        clock_ns      += G2D_DEVICE_TIMEOUT_NS;
        assert(p.device.quiesce_pending() == G2D_TIMED_OUT);
        p.retained();
        p.recovery[0] = 1;
        p.fifo[6]     = p.device.recovery_fence_;
        assert(p.device.quiesce_pending() == G2D_DEVICE_LOST && !p.device.healthy());
    }
}
} // namespace

namespace gpu {
uint32_t VmwareSvga::read(uint32_t) const
{
    assert(false);
    return 0;
}
void VmwareSvga::write(uint32_t index, uint32_t value) const
{
    assert(this == model);
    if (index == 49)
    {
        command_high = uint64_t(value) << 32;
        return;
    }
    assert(index == 48);
    const uint64_t physical = command_high | (value & ~63U);
    auto          *header   = static_cast<uint32_t *>(address(physical));
    if ((value & 63) == 63)
    {
        ++controls;
        assert(physical == device_commands_.physical && header[16] == 1 && header[17] == 1 && header[18] == 0);
        header[0] = control_status;
    }
    else
    {
        ++submissions;
        assert(physical == recovery_commands_.physical && (value & 63) == 0);
    }
}
} // namespace gpu

extern "C" uint64_t gpu_now_ns()
{
    return clock_ns;
}
extern "C" void gpu_sleep_ns(uint64_t ns)
{
    clock_ns += ns;
}

int main()
{
    late_completion();
    quarantine();
    recover_render_error();
    reject_ambiguous_recovery();
    std::puts(
        "SVGA quiesce: late completion, independent parser-error fence, wrap and ambiguous-fault quarantine passed");
}
