#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#define main audio_demo_main
#include "../user/audio_demo.cpp"
#undef main

static std::string log_text;
static std::vector<std::string> paths;
static unsigned stream_opens, stream_closes, player_closes, queries, fail_open;
static int mp3_error, worker_error;
static bool fail_close, player_started;

extern "C" void xapi_OutputSerial(char *text) { log_text += text; }
extern "C" void xapi_Sleep(unsigned long long) {}

extern "C" XAudioResult xapi_AudioOpen(const XAudioDesc *, XAudioHandle *stream)
{
    ++stream_opens;
    if (stream_opens == fail_open) return -EACCES;
    *stream = stream_opens;
    return 0;
}

extern "C" XAudioResult xapi_AudioWrite(XAudioHandle, const void *, XAudioU32 frames, XAudioI32)
{
    return frames;
}

extern "C" XAudioResult xapi_AudioControl(XAudioHandle, XAudioU32) { return 0; }

extern "C" XAudioResult xapi_AudioWait(XAudioHandle, XAudioU32, XAudioI32, XAudioU32 *events)
{
    *events = XAUDIO_DRAINED;
    return 0;
}

extern "C" XAudioResult xapi_AudioQuery(XAudioHandle, XAudioStatus *status)
{
    status->played_frames = 8192;
    status->pending_frames = 0;
    return 0;
}

extern "C" XAudioResult xapi_AudioClose(XAudioHandle stream)
{
    ++stream_closes;
    return fail_close && stream == 1 ? -EIO : 0;
}

extern "C" XAudioResult xapi_AudioPlayerOpen(const char *path, XAudioPlayer *player)
{
    paths.emplace_back(path);
    if (strstr(path, ".wav") || !strcmp(path, "/missing.mp3")) return -ENOENT;
    if (mp3_error) return mp3_error;
    *player = 42;
    return 0;
}

extern "C" XAudioResult xapi_AudioPlayerSetVolume(XAudioPlayer, XAudioU32) { return 0; }
extern "C" XAudioResult xapi_AudioPlayerPlay(XAudioPlayer) { player_started = true; return 0; }

extern "C" XAudioResult xapi_AudioPlayerQuery(XAudioPlayer, XAudioPlayerStatus *status)
{
    assert(player_started);
    ++queries;
    status->state = worker_error ? XAUDIO_PLAYER_ERROR : queries > 1200 ? XAUDIO_PLAYER_COMPLETED :
                                                                       XAUDIO_PLAYER_PLAYING;
    status->position_ns = queries * 10000000ULL;
    status->duration_ns = XAUDIO_DURATION_UNKNOWN;
    status->error = worker_error;
    return 0;
}

extern "C" XAudioResult xapi_AudioPlayerSeek(XAudioPlayer, XAudioU64) { return 0; }
extern "C" XAudioResult xapi_AudioPlayerClose(XAudioPlayer) { ++player_closes; return 0; }

static void reset()
{
    log_text.clear();
    paths.clear();
    stream_opens = stream_closes = player_closes = queries = fail_open = 0;
    mp3_error = worker_error = 0;
    fail_close = player_started = false;
}

static int run(const char *path = nullptr)
{
    char name[] = "audio-demo";
    char *argv[] = {name, const_cast<char *>(path), nullptr};
    return audio_demo_main(path ? 2 : 1, argv);
}

static void failed()
{
    assert(log_text.find("XAudio: ALL PASS") == std::string::npos);
    assert(log_text.find("FAIL") != std::string::npos);
}

int main()
{
    reset();
    mp3_error = -EACCES;
    assert(run() == 1);
    assert(paths == std::vector<std::string>({"/xaudio-test.wav", "/xaudio-test.mp3"}));
    assert(log_text.find("SKIP /xaudio-test.wav") != std::string::npos);
    assert(log_text.find("FAIL /xaudio-test.mp3: -13 (permission denied)") != std::string::npos);
    assert(!player_started && !player_closes && stream_closes == 2);
    failed();

    // A fresh explicit run may retry. A valid long MP3 must complete, even
    // though its duration is unknown and it exceeds the old ten-second cap.
    reset();
    assert(run() == 0 && queries == 1201 && player_closes == 1 && stream_closes == 2);
    assert(log_text.find("ALL PASS") != std::string::npos);

    reset();
    mp3_error = -ENOENT;
    assert(run() == 0 && !player_started);
    assert(log_text.find("SKIP /xaudio-test.mp3") != std::string::npos);

    reset();
    assert(run("/missing.mp3") == 1);
    assert(log_text.find("SKIP") == std::string::npos);
    failed();

    reset();
    mp3_error = -ENOEXEC;
    assert(run() == 1 && !player_started);
    failed();

    reset();
    worker_error = -EACCES;
    assert(run() == 1 && player_closes == 1);
    assert(log_text.find("player query: -13 (permission denied)") != std::string::npos);
    failed();

    reset();
    fail_open = 2;
    assert(run() == 1 && stream_closes == 1 && paths.empty());
    failed();

    reset();
    fail_close = true;
    assert(run() == 1 && stream_closes == 2 && player_closes == 1);
    failed();
    std::puts("Audio demo denial, retry, missing files, long playback and cleanup passed");
}
