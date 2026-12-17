// SPDX-License-Identifier: Apache-2.0
#pragma once

namespace native_wayland
{
// Requests already retained by the protocol core need no timer wait. Keep
// input/flush and connection round-robin boundaries after every request, and
// retain a bounded point to yield even under a persistent wire backlog.
class DispatchBudget
{
  public:
    static constexpr unsigned round_limit = 16;

    bool should_sleep(bool buffered)
    {
        if (!buffered)
        {
            buffered_rounds_ = 0;
            return true;
        }
        if (++buffered_rounds_ < round_limit) return false;
        buffered_rounds_ = 0;
        return true;
    }

  private:
    unsigned buffered_rounds_ = 0;
};
} // namespace native_wayland
