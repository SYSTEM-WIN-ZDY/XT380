#include <xaudio.h>
#include <xaudio_player.h>
#include <xtuiapi.h>
#include <stdio.h>
#include <errno.h>

static bool check(bool condition, const char *name)
{
    char text[160];
    snprintf(text, sizeof(text), "XAudio: %s %s\n", condition ? "PASS" : "FAIL", name);
    xapi_OutputSerial(text);
    return condition;
}

static bool check_result(XAudioResult result, const char *name)
{
    if (result == 0) return check(true, name);
    char text[256];
    snprintf(text, sizeof(text), "XAudio: FAIL %s: %lld%s\n", name, result,
             result == -EACCES ? " (permission denied)" : "");
    xapi_OutputSerial(text);
    return false;
}

static XAudioDesc description(unsigned rate, unsigned channels)
{
    XAudioDesc d = {};
    d.size = sizeof(d);
    d.version = XAUDIO_ABI_VERSION;
    d.direction = XAUDIO_PLAYBACK;
    d.format = XAUDIO_S16_LE;
    d.sample_rate = rate;
    d.channels = channels;
    return d;
}

static bool write_all(XAudioHandle stream, const int16_t *pcm, unsigned channels, unsigned frames)
{
    unsigned done = 0;
    while (done < frames)
    {
        XAudioResult n = xapi_AudioWrite(stream, pcm + done * channels, frames - done, 2000);
        if (n <= 0) return false;
        done += (unsigned)n;
    }
    return true;
}

static bool player_test(const char *path, bool optional = false)
{
    XAudioPlayer p;
    // Open requests only the read access needed for this path. An access()
    // probe would also require metadata rights and could hide a refusal.
    XAudioResult result = xapi_AudioPlayerOpen(path, &p);
    if (optional && result == -ENOENT)
    {
        char text[256];
        snprintf(text, sizeof(text), "XAudio: SKIP %s (sample not installed)\n", path);
        xapi_OutputSerial(text);
        return true;
    }
    if (!check_result(result, path)) return false;
    bool ok = check_result(xapi_AudioPlayerSetVolume(p, 32768), "player volume");
    if (ok) ok = check_result(xapi_AudioPlayerPlay(p), "player start");
    XAudioPlayerStatus status = {};
    status.size = sizeof(status);
    status.version = XAUDIO_ABI_VERSION;
    bool done = false;
    XAudioU64 position = 0;
    XAudioU64 reported = 0;
    // Long MP3s have an unknown duration. Time out only if playback stalls,
    // rather than treating every track longer than ten seconds as a failure.
    for (unsigned idle = 0; ok && idle < 1000; ++idle)
    {
        result = xapi_AudioPlayerQuery(p, &status);
        if (result == 0 && status.state == XAUDIO_PLAYER_ERROR) result = status.error ? status.error : -EIO;
        if (result < 0)
        {
            ok = check_result(result, "player query");
            break;
        }
        if (status.state == XAUDIO_PLAYER_COMPLETED) { done = true; break; }
        if (status.position_ns > position)
        {
            position = status.position_ns;
            idle = 0;
        }
        if (status.position_ns - reported >= 5000000000ULL)
        {
            char text[160];
            snprintf(text, sizeof(text), "XAudio: playing %llu ms\n", status.position_ns / 1000000ULL);
            xapi_OutputSerial(text);
            reported = status.position_ns;
        }
        xapi_Sleep(10);
    }
    ok &= check(done && status.position_ns > 0, "player hardware completion");
    if (ok) ok = check_result(xapi_AudioPlayerSeek(p, 0), "player seek");
    ok &= check_result(xapi_AudioPlayerClose(p), "player join/close");
    return ok;
}

extern "C" int main(int argc, char **argv)
{
    xapi_OutputSerial((char *)"XAudio: smoke begin\n");
    XAudioHandle a = 0, b = 0;
    XAudioDesc da = description(48000, 2), db = description(44100, 1);
    if (!check_result(xapi_AudioOpen(&da, &a), "open stereo")) return 1;
    if (!check_result(xapi_AudioOpen(&db, &b), "open concurrent mono"))
    {
        check_result(xapi_AudioClose(a), "close stereo");
        return 1;
    }
    int16_t stereo[512], mono[256];
    bool ok = true;
    for (unsigned block = 0; block < 32; ++block)
    {
        for (unsigned i = 0; i < 256; ++i)
        {
            stereo[i * 2] = stereo[i * 2 + 1] = ((block * 256 + i) / 55 & 1) ? 4000 : -4000;
            mono[i] = ((block * 256 + i) / 33 & 1) ? 3000 : -3000;
        }
        if (!write_all(a, stereo, 2, 256) || !write_all(b, mono, 1, 256)) { ok = false; break; }
        if (!block)
        {
            ok &= xapi_AudioControl(a, XAUDIO_START) == 0;
            ok &= xapi_AudioControl(b, XAUDIO_START) == 0;
        }
    }
    ok &= check(ok, "concurrent writes and resampling");
    uint32_t events = 0;
    ok &= check(xapi_AudioControl(a, XAUDIO_DRAIN) == 0 &&
                xapi_AudioWait(a, XAUDIO_DRAINED, 3000, &events) == 0 && (events & XAUDIO_DRAINED), "stereo drain");
    ok &= check(xapi_AudioControl(b, XAUDIO_DRAIN) == 0 &&
                xapi_AudioWait(b, XAUDIO_DRAINED, 3000, &events) == 0 && (events & XAUDIO_DRAINED), "mono drain");
    XAudioStatus status = {};
    status.size = sizeof(status); status.version = 1;
    ok &= check(xapi_AudioQuery(a, &status) == 0 && status.played_frames == 8192 && !status.pending_frames,
                "hardware frame accounting");
    ok &= check_result(xapi_AudioClose(a), "close stereo");
    ok &= check_result(xapi_AudioClose(b), "close mono");
    if (argc > 1) ok &= player_test(argv[1]);
    else
    {
        ok &= player_test("/xaudio-test.wav", true);
        ok &= player_test("/xaudio-test.mp3", true);
    }
    xapi_OutputSerial((char *)(ok ? "XAudio: ALL PASS\n" : "XAudio: FAILED\n"));
    return ok ? 0 : 1;
}
