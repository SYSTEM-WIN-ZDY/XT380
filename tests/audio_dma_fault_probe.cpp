#include <audio_backend.h>
#include <errno.h>
#include <proto.hpp>

extern "C" const AudioBackend *__real__Z13audio_backendv();

namespace {
const AudioBackend *device;
spin_t              wrapper_lock = SPIN_INIT;
int                 progress(uint64_t *completed)
{
    static bool injected;
    int         result = device->progress(completed);
    if (!result && !injected && *completed >= 2)
    {
        injected = true;
        write_serial_string("AUDIO_RUNTIME injected DMA loss\n");
        return -EIO;
    }
    return result;
}
} // namespace

extern "C" const AudioBackend *__wrap__Z13audio_backendv()
{
    static AudioBackend wrapped;
    const AudioBackend *selected = __real__Z13audio_backendv();
    if (!selected) return nullptr;
    spin_lock(&wrapper_lock);
    if (!device)
    {
        device           = selected;
        wrapped          = *device;
        wrapped.progress = progress;
    }
    spin_unlock(&wrapper_lock);
    return &wrapped;
}
