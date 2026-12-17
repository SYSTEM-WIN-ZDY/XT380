#include <xmp3.h>
#include <xtuiapi.h>
#include <stdio.h>

extern "C" int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/xaudio-test.mp3";
    XMp3Handle decoder;
    XMp3Result result = xapi_Mp3DecoderOpenFile(path, &decoder);
    char message[160];
    if (result < 0)
    {
        snprintf(message, sizeof(message), "XMP3 open failed: %lld\n", result);
        xapi_OutputSerial(message);
        return 1;
    }
    XMp3Info info = {};
    info.size = sizeof(info);
    info.version = XMP3_ABI_VERSION;
    result = xapi_Mp3DecoderGetInfo(decoder, &info);
    short pcm[2048];
    XAudioU64 frames = 0;
    while (result == 0)
    {
        XMp3Result count = xapi_Mp3DecoderReadPCM(decoder, pcm, 1024);
        if (count <= 0) { result = count; break; }
        frames += count;
    }
    XAudioU64 actual = ~0ULL;
    bool ok = result == 0 && frames > 0 && xapi_Mp3DecoderSeek(decoder, 0, &actual) == 0 && actual == 0 &&
              xapi_Mp3DecoderReadPCM(decoder, pcm, 1024) > 0;
    snprintf(message, sizeof(message), "XMP3 %s: rate=%u channels=%u frames=%llu\n",
             ok ? "PASS" : "FAIL", info.sample_rate, info.channels, frames);
    xapi_OutputSerial(message);
    xapi_Mp3DecoderClose(decoder);
    return ok ? 0 : 1;
}
