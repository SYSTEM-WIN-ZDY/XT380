#include "vmmouse.h"

namespace ps2 {
namespace {
constexpr uint32_t kMagic = 0x564d5868;
constexpr uint32_t kPort  = 0x5658;

constexpr uint32_t kGetVersion      = 10;
constexpr uint32_t kPointerData     = 39;
constexpr uint32_t kPointerStatus   = 40;
constexpr uint32_t kPointerCommand  = 41;
constexpr uint32_t kPointerRestrict = 86;

constexpr uint32_t kEnable          = 0x45414552;
constexpr uint32_t kDisable         = 0x000000f5;
constexpr uint32_t kRequestAbsolute = 0x53424152;
constexpr uint32_t kVersionId       = 0x3442554a;
constexpr uint32_t kRelativePacket  = 0x00010000;
constexpr uint32_t kError           = 0xffff0000;

constexpr uint32_t kLeftButton         = 0x20;
constexpr uint32_t kRightButton        = 0x10;
constexpr uint32_t kMiddleButton       = 0x08;
constexpr uint32_t kMaximumQueuedWords = 1024;
} // namespace

bool vmware_backdoor_supported()
{
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    if (!(ecx & (1U << 31))) return false;

    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0x40000000), "c"(0));
    return eax >= 0x40000000 && ebx == 0x61774d56 && ecx == 0x4d566572 && edx == 0x65726177;
}

uint32_t vmware_backdoor_call(void *, uint32_t command, uint32_t input, uint32_t *out_b, uint32_t *out_c,
                              uint32_t *out_d)
{
    uint32_t eax = kMagic, ebx = input, ecx = command, edx = kPort, esi = 0, edi = 0;
    __asm__ volatile("inl %%dx, %%eax"
                     : "+a"(eax), "+b"(ebx), "+c"(ecx), "+d"(edx), "+S"(esi), "+D"(edi)
                     :
                     : "memory", "cc");
    if (out_b) *out_b = ebx;
    if (out_c) *out_c = ecx;
    if (out_d) *out_d = edx;
    return eax;
}

uint32_t VMwareMouseProtocol::call(uint32_t command, uint32_t input, uint32_t *out_b, uint32_t *out_c,
                                   uint32_t *out_d) const
{
    return hypercall_(context_, command, input, out_b, out_c, out_d);
}

bool VMwareMouseProtocol::initialize(bool supported, Hypercall hypercall, void *context)
{
    if (active_) return true;
    if (!supported || !hypercall) return false;

    hypercall_                  = hypercall;
    context_                    = context;
    uint32_t       echoed_magic = 0;
    const uint32_t version      = call(kGetVersion, ~kMagic, &echoed_magic);
    if (echoed_magic != kMagic || version == 0xffffffffU) return false;

    call(kPointerCommand, kEnable);
    const uint32_t queued_words = call(kPointerStatus, 0);
    if ((queued_words & kError) == kError || (queued_words & 0xffffU) == 0)
    {
        disable(false);
        return false;
    }

    if (call(kPointerData, 1) != kVersionId)
    {
        disable(false);
        return false;
    }
    call(kPointerRestrict, 1);
    call(kPointerCommand, kRequestAbsolute);
    packet_index_ = 0;
    faulted_      = false;
    active_       = true;
    return true;
}

void VMwareMouseProtocol::disable(bool faulted)
{
    call(kPointerCommand, kDisable);
    packet_index_ = 0;
    active_       = false;
    faulted_      = faulted;
}

void VMwareMouseProtocol::handle_byte(uint8_t byte, EventCallback callback, void *context)
{
    if (!active_) return;
    if (packet_index_ == 0)
    {
        if (byte & 0x08) packet_index_ = 1;
        return;
    }
    if (packet_index_ == 1)
    {
        packet_index_ = 2;
        return;
    }
    packet_index_ = 0;
    drain(callback, context);
}

void VMwareMouseProtocol::drain(EventCallback callback, void *context)
{
    for (uint32_t packet = 0; packet < kMaximumQueuedWords / 4; ++packet)
    {
        const uint32_t status = call(kPointerStatus, 0);
        if ((status & kError) == kError)
        {
            disable(true);
            return;
        }
        const uint32_t queued_words = status & 0xffffU;
        if (!queued_words) return;
        if (queued_words > kMaximumQueuedWords || (queued_words & 3U))
        {
            disable(true);
            return;
        }

        uint32_t         raw_x = 0, raw_y = 0, raw_wheel = 0;
        const uint32_t   button_flags = call(kPointerData, 4, &raw_x, &raw_y, &raw_wheel);
        VMwareMouseEvent event{};
        event.absolute = !(button_flags & kRelativePacket);
        event.x        = static_cast<int32_t>(raw_x);
        event.y        = static_cast<int32_t>(raw_y);
        event.wheel    = -static_cast<int8_t>(raw_wheel & 0xffU);
        event.buttons =
            static_cast<uint8_t>(((button_flags & kLeftButton) ? 1U : 0U) | ((button_flags & kRightButton) ? 2U : 0U) |
                                 ((button_flags & kMiddleButton) ? 4U : 0U));
        if (callback) callback(context, event);
    }
}
} // namespace ps2
