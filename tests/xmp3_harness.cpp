#include "../user/xapi/include/xmp3.h"
#include "../user/xapi/include/file_access.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <vector>
#include <unistd.h>
#include <sys/wait.h>

static long long access_result;
static unsigned file_opens;
extern "C" long long xapi_RequestFileAccess(const char *, unsigned long long access)
{
    assert(access == XFA_READ);
    return access_result;
}
extern "C" unsigned long long enter_syscall(unsigned long long op, unsigned long long a,
    unsigned long long b, unsigned long long c, unsigned long long d, unsigned long long e, unsigned long long f)
{
    if (op == 2) ++file_opens; // SYS_OPEN; refusals cannot reach the file.
    long result = syscall(op, a, b, c, d, e, f);
    return result < 0 ? (unsigned long long)-errno : result;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *file = fopen(argv[1], "rb"); assert(file);
    fseek(file, 0, SEEK_END); long bytes = ftell(file); rewind(file);
    std::vector<unsigned char> input(bytes); assert(fread(input.data(), 1, bytes, file) == (size_t)bytes); fclose(file);
    XMp3Handle a, b;
    const long long denied_results[] = {8, 2, -EACCES};
    for (long long denied : denied_results)
    {
        access_result = denied;
        assert(xapi_Mp3DecoderOpenFile(argv[1], &a) == -EACCES && !file_opens);
    }
    access_result = -ENOENT;
    assert(xapi_Mp3DecoderOpenFile(argv[1], &a) == -ENOENT && !file_opens);
    access_result = 0;
    assert(xapi_Mp3DecoderOpenFile(argv[1], &a) == 0);
    assert(xapi_Mp3DecoderOpenMemory(input.data(), input.size(), 0, &b) == 0);
    // Copy mode owns its input; changing the original cannot change PCM.
    auto original = input; for (auto &v : input) v = 0;
    XMp3Info info{sizeof(info), 1};
    assert(xapi_Mp3DecoderGetInfo(a, &info) == 0);
    assert((info.channels == 1 || info.channels == 2) && (info.sample_rate == 12000 || info.sample_rate == 44100));
    assert(info.total_frames == XMP3_FRAMES_UNKNOWN);
    short pa[74], pb[74]; unsigned long long total = 0;
    std::vector<short> linear;
    for (;;)
    {
        auto na = xapi_Mp3DecoderReadPCM(a, pa, 37), nb = xapi_Mp3DecoderReadPCM(b, pb, 37);
        assert(na >= 0 && na == nb);
        for (int i = 0; i < na * info.channels; ++i) assert(pa[i] == pb[i]);
        linear.insert(linear.end(), pa, pa + na * info.channels);
        total += na;
        if (!na) break;
    }
    assert(total > 1000);
    assert(xapi_Mp3DecoderGetInfo(a, &info) == 0 && info.total_frames == total && (info.flags & XMP3_EOF));
    unsigned long long actual;
    assert(xapi_Mp3DecoderSeek(a, 100, &actual) == 0 && actual == 100);
    assert(xapi_Mp3DecoderSeek(b, 100, &actual) == 0);
    assert(xapi_Mp3DecoderReadPCM(a, pa, 37) == 37 && xapi_Mp3DecoderReadPCM(b, pb, 37) == 37);
    for (int i = 0; i < 37 * info.channels; ++i) assert(pa[i] == pb[i]);
    // Forward and backward seeks must match sequential PCM even when early
    // frames are skipped without synthesis.
    for (auto frame : {total * 3 / 4, total / 2})
    {
        assert(xapi_Mp3DecoderSeek(a, frame, &actual) == 0 && actual == frame);
        assert(xapi_Mp3DecoderReadPCM(a, pa, 37) == 37);
        for (unsigned i = 0; i < 37 * info.channels; ++i)
            assert(pa[i] == linear[frame * info.channels + i]);
    }
    assert(xapi_Mp3DecoderSeek(a, total + 1, &actual) == -EINVAL);
    auto child = fork(); assert(child >= 0);
    if (!child) _exit(xapi_Mp3DecoderClose(a) == -EBADF ? 0 : 1);
    int status; waitpid(child, &status, 0); assert(status == 0);
    assert(xapi_Mp3DecoderClose(a) == 0 && xapi_Mp3DecoderClose(a) == -EBADF);
    assert(xapi_Mp3DecoderClose(b) == 0);
    assert(xapi_Mp3DecoderOpenMemory(original.data(), original.size(), XMP3_MEMORY_BORROW, &a) == 0);
    assert(xapi_Mp3DecoderClose(a) == 0);
    assert(xapi_Mp3DecoderOpenMemory(input.data(), input.size(), 0, &a) == -ENOEXEC);
    assert(xapi_Mp3DecoderOpenMemory(input.data(), XMP3_MAX_MEMORY_BYTES + 1, 0, &a) == -EFBIG);
    puts("XMP3 standalone: PASS");
}
