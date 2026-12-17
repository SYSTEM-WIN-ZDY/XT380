#include <stdio.h>
#include <xaudio_player.h>
#include <xtuiapi.h>

extern "C" int audio_demo_main(int, char **);

#ifndef AUDIO_RUNTIME_MP3_SECONDS
#    define AUDIO_RUNTIME_MP3_SECONDS 1
#endif

static bool mp3_prefix()
{
    XAudioPlayer player = 0;
    XAudioResult result = xapi_AudioPlayerOpen("/xaudio-test.mp3", &player);
    if (result < 0) return false;
    bool               ok     = xapi_AudioPlayerPlay(player) == 0;
    XAudioPlayerStatus status = {};
    status.size               = sizeof(status);
    status.version            = XAUDIO_ABI_VERSION;
    bool      progressed      = false;
    XAudioU64 previous        = 0;
    for (unsigned idle = 0; ok && idle < 2000; ++idle)
    {
        ok = xapi_AudioPlayerQuery(player, &status) == 0 && status.state != XAUDIO_PLAYER_ERROR;
        if (ok && status.position_ns >= AUDIO_RUNTIME_MP3_SECONDS * 1000000000ULL)
        {
            progressed = true;
            break;
        }
        if (status.position_ns > previous)
        {
            previous = status.position_ns;
            idle     = 0;
        }
        if (status.state == XAUDIO_PLAYER_COMPLETED) break;
        xapi_Sleep(10);
    }
    ok &= progressed;
    char text[200];
    snprintf(text, sizeof(text), "AUDIO_RUNTIME mp3 state=%u error=%lld position_ms=%llu\n", status.state, status.error,
             status.position_ns / 1000000ULL);
    xapi_OutputSerial(text);
    if (ok)
    {
        result = xapi_AudioPlayerStop(player);
        snprintf(text, sizeof(text), "AUDIO_RUNTIME mp3 stop=%lld\n", result);
        xapi_OutputSerial(text);
        ok = result == 0;
        if (ok) ok = xapi_AudioPlayerSeek(player, 0) == 0;
    }
    ok &= xapi_AudioPlayerClose(player) == 0;
    return ok;
}

// Distinct channels make swapped, duplicated or incorrectly clocked output
// visible in the host capture. Drain verifies source-frame accounting too.
static bool channel_test()
{
    XAudioDeviceInfo info = {};
    info.size             = sizeof(info);
    info.version          = XAUDIO_ABI_VERSION;
    if (xapi_AudioGetDeviceInfo(0, &info) < 0) return false;
    XAudioDesc desc  = {};
    desc.size        = sizeof(desc);
    desc.version     = XAUDIO_ABI_VERSION;
    desc.direction   = XAUDIO_PLAYBACK;
    desc.format      = XAUDIO_S16_LE;
    desc.sample_rate = 48000;
    desc.channels    = 2;
    XAudioHandle stream;
    if (xapi_AudioOpen(&desc, &stream) < 0) return false;
    bool     ok    = true;
    unsigned frame = 0;
    while (ok && frame < 48000)
    {
        int16_t  pcm[256 * 2];
        unsigned count = 48000 - frame;
        if (count > 256) count = 256;
        for (unsigned i = 0; i < count; ++i)
        {
            pcm[i * 2]     = ((frame + i) / 48 & 1) ? 5000 : -5000;
            pcm[i * 2 + 1] = ((frame + i) / 24 & 1) ? 5000 : -5000;
        }
        unsigned written = 0;
        while (ok && written < count)
        {
            XAudioResult n = xapi_AudioWrite(stream, pcm + written * 2, count - written, 2000);
            ok             = n > 0;
            if (ok) written += (unsigned)n;
        }
        if (!frame && ok) ok = xapi_AudioControl(stream, XAUDIO_START) == 0;
        frame += count;
    }
    uint32_t events = 0;
    ok              = ok && xapi_AudioControl(stream, XAUDIO_DRAIN) == 0 &&
         xapi_AudioWait(stream, XAUDIO_DRAINED, 5000, &events) == 0 && (events & XAUDIO_DRAINED);
    XAudioStatus status = {};
    status.size         = sizeof(status);
    status.version      = XAUDIO_ABI_VERSION;
    ok  = ok && xapi_AudioQuery(stream, &status) == 0 && status.played_frames == 48000 && !status.pending_frames;
    ok &= xapi_AudioClose(stream) == 0;
    char text[240];
    snprintf(text, sizeof(text), "AUDIO_RUNTIME channels %s source_frames=%llu native_rate=%u name=%s\n",
             ok ? "PASS" : "FAIL", status.played_frames, info.native_rate, info.name);
    xapi_OutputSerial(text);
    return ok;
}

extern "C" int main()
{
    xapi_OutputSerial((char *)"AUDIO_RUNTIME idle wait begin\n");
    xapi_Sleep(35000);
    char  name[] = "audio-demo";
    char  path[] = "/audio-probe.wav";
    char *args[] = {name, path, NULL};
    // The test kernel injects one DMA loss. Existing handles must fail; the
    // next ordinary demo invocation must be able to create a fresh session.
#ifndef AUDIO_RUNTIME_NO_FAULT
    bool failed = audio_demo_main(2, args) != 0;
    xapi_OutputSerial((char *)(failed ? "AUDIO_RUNTIME expected DMA failure observed\n"
                                      : "AUDIO_RUNTIME FAIL missing injected failure\n"));
    xapi_Sleep(1000);
#else
    bool failed = true;
#endif
    bool retry    = audio_demo_main(2, args) == 0;
    bool channels = retry && channel_test();
    bool mp3      = channels && mp3_prefix();
    bool ok       = failed && retry && mp3;
    xapi_OutputSerial(
        (char *)(mp3 ? "AUDIO_RUNTIME bundled MP3 prefix PASS\n" : "AUDIO_RUNTIME bundled MP3 prefix FAIL\n"));
    // UART logging is lossy under concurrent serial traffic. Repeat the
    // terminal marker after yielding so the host can observe a complete line.
    for (unsigned i = 0; i < 3; ++i)
    {
        xapi_OutputSerial((char *)(ok ? "AUDIO_RUNTIME COMPLETE failures=0\n" : "AUDIO_RUNTIME COMPLETE failures=1\n"));
        xapi_Sleep(500);
    }
    return ok ? 0 : 1;
}
