// Product Paint recorder -> managed compositor -> real Intel adapter, with
// independent PCI/MMIO/command consumers in the existing owner fixtures.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type"
#define main unused_intel_owner_main
#define g2d_platform_is_worker owner_model_is_worker
#define g2d_platform_sleep owner_model_sleep
#if XJ380_PAINT_SKYLAKE
#include "intel_skylake_device_harness.cpp"
#else
#include "intel_device_harness.cpp"
#endif
#undef g2d_platform_sleep
#undef g2d_platform_is_worker
#undef main
#pragma GCC diagnostic pop

#include "gpu_paint_batch_cases.h"
#include "gpu_live_paint_cases.h"

namespace {
bool paint_application;
}

bool g2d_platform_is_worker()
{
    return !paint_application && owner_model_is_worker();
}

void g2d_platform_sleep(uint64_t ns)
{
    owner_model_sleep(ns);
    if (paint_application)
    {
        // A sleeping caller lets the permanent worker advance the actual FIFO.
        // The recorder cannot execute callbacks itself or bypass readback's
        // ordinary-task requirement by pretending to be that worker.
        paint_application = false;
        assert(g2d_service() >= G2D_OK);
        paint_application = true;
    }
}

int main()
{
    for (const auto format : {G2D_RGBA8888, G2D_BGRA8888})
    {
#if XJ380_PAINT_SKYLAKE
        Device              device;
        device.registers[0x229c] = 0;
        gpu::SkylakeBackend  backend;
        const char         *name = "skylake";
#else
        Device              device(1, true);
        gpu::HaswellBackend backend;
        const char         *name = "haswell";
#endif
        const G2DSurfaceDesc display{193, 97, 832, format, G2D_ALPHA_STRAIGHT};
        const auto          aperture = device.firmware_display(193, 97, 832, format);
        auto                io       = device.io();
        assert(backend.initialize(device.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
        assert(backend.configure_display(display, aperture) == G2D_OK && backend.install_display() == G2D_OK);
        paint_application = true;
        verify_gpu_paint_batch_frames(device, display, name, [] { g2d_platform_sleep(1000000); });
        paint_application = false;
        const auto visible = device.visible_scanout();
        assert(g2d_unregister_driver(&backend) == G2D_OK && device.firmware == visible);
        assert(device.memory.empty() && device.table == device.original && backend.firmware_output_preserved());
    }
#if XJ380_PAINT_SKYLAKE
    gen95_backend([](const char *backend) {
        verify_gpu_live_draws(backend);
        verify_gpu_disjoint_composites(backend);
    });
#endif
    std::puts("PASS Intel Paint, retained composition, explicit CPU boundary and native scanout");
}
