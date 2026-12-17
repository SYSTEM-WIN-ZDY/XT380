#pragma once

#include <stdint.h>

namespace ps2 {
struct VMwareMouseEvent
{
    int32_t x, y, wheel;
    uint8_t buttons;
    bool    absolute;
};

class VMwareMouseProtocol {
  public:
    using Hypercall     = uint32_t (*)(void *, uint32_t, uint32_t, uint32_t *, uint32_t *, uint32_t *);
    using EventCallback = void (*)(void *, const VMwareMouseEvent &);

    bool initialize(bool supported, Hypercall hypercall, void *context);
    void handle_byte(uint8_t byte, EventCallback callback, void *context);
    bool active() const
    {
        return active_;
    }
    bool faulted() const
    {
        return faulted_;
    }

  private:
    uint32_t call(uint32_t command, uint32_t input, uint32_t *out_b = nullptr, uint32_t *out_c = nullptr,
                  uint32_t *out_d = nullptr) const;
    void     drain(EventCallback callback, void *context);
    void     disable(bool faulted);

    Hypercall hypercall_{};
    void     *context_{};
    uint8_t   packet_index_{};
    bool      active_{};
    bool      faulted_{};
};

bool     vmware_backdoor_supported();
uint32_t vmware_backdoor_call(void *context, uint32_t command, uint32_t input, uint32_t *out_b, uint32_t *out_c,
                              uint32_t *out_d);
} // namespace ps2
