// SPDX-License-Identifier: Apache-2.0
// Test-only standalone fallback, with no product symbols or headers.
#include <proto.hpp>
#include <task/scheduler.h>
#include <wsod.h>
extern "C" bool __real__Z20serial_runtime_startv();
static void     trigger(void *)
{
    scheduler_sleep_ns(1000000000ULL);
    no_regs_wsod("QEMU_STANDALONE");
}
extern "C" bool __wrap__Z20serial_runtime_startv()
{
    bool result = __real__Z20serial_runtime_startv();
    create_kernel_thread((void *)trigger, nullptr, (char *)"STANDALONE_WSOD", nullptr);
    return result;
}
