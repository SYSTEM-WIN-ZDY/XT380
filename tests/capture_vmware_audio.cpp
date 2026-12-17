// SPDX-License-Identifier: Apache-2.0
// Host-only Windows verifier. Capture only the specified test VM process tree.
// Uses Microsoft's documented WASAPI process-loopback activation API.
#include <algorithm>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mmdeviceapi.h>
#include <string>
#include <vector>
#include <windows.h>
#include <wrl.h>

using namespace Microsoft::WRL;
static void check(HRESULT result)
{
    if (FAILED(result))
    {
        std::fprintf(stderr, "WASAPI error 0x%08lx\n", result);
        std::exit(1);
    }
}
class Activation final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase, IActivateAudioInterfaceCompletionHandler> {
  public:
    HANDLE               done   = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HRESULT              result = E_PENDING;
    ComPtr<IAudioClient> client;
    ~Activation()
    {
        CloseHandle(done);
    }
    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation *operation) override
    {
        ComPtr<IUnknown> object;
        HRESULT          activation;
        result = operation->GetActivateResult(&activation, &object);
        if (SUCCEEDED(result)) result = activation;
        if (SUCCEEDED(result)) result = object.As(&client);
        SetEvent(done);
        return S_OK;
    }
};
int wmain(int argc, wchar_t **argv)
{
    if (argc != 4)
    {
        std::fwprintf(stderr, L"usage: capture_vmware_audio PID seconds output.wav\n");
        return 2;
    }
    DWORD pid     = wcstoul(argv[1], nullptr, 10);
    DWORD seconds = wcstoul(argv[2], nullptr, 10);
    if (!pid || !seconds || seconds > 300) return 2;
    check(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    AUDIOCLIENT_ACTIVATION_PARAMS parameters                 = {};
    parameters.ActivationType                                = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    parameters.ProcessLoopbackParams.TargetProcessId         = pid;
    parameters.ProcessLoopbackParams.ProcessLoopbackMode     = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT variant                                      = {};
    variant.vt                                               = VT_BLOB;
    variant.blob.cbSize                                      = sizeof(parameters);
    variant.blob.pBlobData                                   = reinterpret_cast<BYTE *>(&parameters);
    auto                                          activation = Make<Activation>();
    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    check(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &variant,
                                      activation.Get(), &operation));
    if (WaitForSingleObject(activation->done, 10000) != WAIT_OBJECT_0) return 3;
    check(activation->result);
    WAVEFORMATEX format = {WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    auto         client = activation->client;
    check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                             AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                 AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                             0, 0, &format, nullptr));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    check(client->SetEventHandle(event));
    ComPtr<IAudioCaptureClient> capture;
    check(client->GetService(IID_PPV_ARGS(&capture)));
    FILE *file = nullptr;
    if (_wfopen_s(&file, argv[3], L"wb")) return 4;
    uint32_t header[11] = {0x46464952, 36,     0x45564157, 0x20746d66, 16, 0x00020001,
                           48000,      192000, 0x00100004, 0x61746164, 0};
    std::fwrite(header, sizeof(header), 1, file);
    check(client->Start());
    uint32_t     bytes = 0;
    unsigned     peak = 0, discontinuities = 0;
    ULONGLONG    end       = GetTickCount64() + seconds * 1000ULL;
    std::wstring stop_file = std::wstring(argv[3]) + L".stop";
    while (GetTickCount64() < end && GetFileAttributesW(stop_file.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        WaitForSingleObject(event, 100);
        UINT32 frames;
        check(capture->GetNextPacketSize(&frames));
        while (frames)
        {
            BYTE *data;
            DWORD flags;
            check(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr));
            if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) ++discontinuities;
            std::vector<BYTE> silence;
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT)
            {
                silence.resize(frames * 4);
                data = silence.data();
            }
            const int16_t *samples = reinterpret_cast<const int16_t *>(data);
            for (unsigned i = 0; i < frames * 2; ++i)
                peak = (std::max)(peak, unsigned(std::abs(int(samples[i]))));
            std::fwrite(data, 4, frames, file);
            bytes += frames * 4;
            check(capture->ReleaseBuffer(frames));
            check(capture->GetNextPacketSize(&frames));
        }
    }
    check(client->Stop());
    header[1]  = bytes + 36;
    header[10] = bytes;
    std::rewind(file);
    std::fwrite(header, sizeof(header), 1, file);
    std::fclose(file);
    CloseHandle(event);
    std::printf("process=%lu seconds=%.3f peak=%u discontinuities=%u\n", pid, bytes / 192000.0, peak, discontinuities);
    return peak > 64 ? 0 : 5;
}
