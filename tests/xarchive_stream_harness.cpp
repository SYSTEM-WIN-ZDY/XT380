#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// Include the real ZIP writer so its 64-bit directory/offset path can be
// exercised after a sparse prefix, without writing four GiB of dummy data.
#include "../user/xarchive/archive.cpp"

struct Source
{
    const std::vector<uint8_t> *data;
    size_t position, step;
    size_t fail_at;
};

struct Sink
{
    std::vector<uint8_t> data;
    size_t maximum;
};

static ssize_t read_bytes(void *context, void *buffer, size_t capacity)
{
    Source *source = (Source *)context;
    if (source->position >= source->fail_at) return -1;
    size_t available = source->data->size() - source->position;
    if (capacity > available) capacity = available;
    if (capacity > source->step) capacity = source->step;
    if (capacity > source->fail_at - source->position) capacity = source->fail_at - source->position;
    memcpy(buffer, source->data->data() + source->position, capacity);
    source->position += capacity;
    return (ssize_t)capacity;
}

static int write_bytes(void *context, const void *buffer, size_t size)
{
    Sink *sink = (Sink *)context;
    if (size > sink->maximum - sink->data.size()) return -1;
    const uint8_t *data = (const uint8_t *)buffer;
    sink->data.insert(sink->data.end(), data, data + size);
    return 0;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::string root = argv[1];
    std::vector<uint8_t> plain(200000);
    uint32_t random = 380;
    for (size_t i = 0; i < plain.size(); ++i)
    {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        plain[i] = i < 70000 ? (uint8_t)random : (uint8_t)(i % 17);
    }
    std::vector<uint8_t> compressed;
    for (size_t step : {1U, 7U, 8192U, 65535U})
    {
        Source source = {&plain, 0, step, (size_t)-1};
        Sink sink = {{}, (size_t)-1};
        uint64_t input_size = 0, output_size = 0;
        assert(xa_deflate_compress_stream(read_bytes, &source, write_bytes, &sink,
                                          &input_size, &output_size) == 0);
        assert(input_size == plain.size() && output_size == sink.data.size());
        Source coded = {&sink.data, 0, step, (size_t)-1};
        Sink decoded = {{}, (size_t)-1};
        assert(xa_deflate_decompress_stream(read_bytes, &coded, sink.data.size(),
                                            write_bytes, &decoded, plain.size()) == 0);
        assert(decoded.data == plain);
        compressed = sink.data;
    }
    for (unsigned failure = 0; failure < 4; ++failure)
    {
        Source source = {&compressed, 0, 7, failure == 0 ? 50 : (size_t)-1};
        Sink sink = {{}, failure == 1 ? 16000 : (size_t)-1};
        uint64_t input_size = compressed.size() + (failure == 2);
        uint64_t output_size = plain.size() - (failure == 3);
        assert(xa_deflate_decompress_stream(read_bytes, &source, input_size,
                                            write_bytes, &sink, output_size) == -1);
    }
    for (bool fail_read : {false, true})
    {
        Source source = {&plain, 0, 7, fail_read ? 50 : (size_t)-1};
        Sink sink = {{}, fail_read ? (size_t)-1 : 8192};
        uint64_t input_size = 0, output_size = 0;
        assert(xa_deflate_compress_stream(read_bytes, &source, write_bytes, &sink,
                                          &input_size, &output_size) == -1);
    }
    std::string input_path = root + "/plain.bin";
    int input = open(input_path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644);
    assert(input >= 0 && write_all(input, plain.data(), plain.size()));
    assert(close(input) == 0);
    int encoded = open((root + "/coded.deflate").c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644);
    assert(encoded >= 0 && write_all(encoded, compressed.data(), compressed.size()));
    assert(close(encoded) == 0);
    int fd = open((root + "/writer-offset.zip").c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644);
    assert(fd >= 0 && write_all(fd, "PK\003\004", 4));
    uint64_t offset = (1ULL << 32) + 123;
    assert(lseek(fd, (off_t)offset, SEEK_SET) == (off_t)offset);
    XaCreateContext context = {};
    context.fd = fd;
    context.format = XA_FORMAT_ZIP;
    context.bytes_written = offset;
    context.zip_entries = (XaZipEntry *)calloc(XA_MAX_ENTRIES, sizeof(XaZipEntry));
    assert(context.zip_entries);
    assert(zip_write_entry(&context, "data.bin", input_path.c_str(), plain.size(), false));
    assert(zip_write_entry(&context, "empty/", NULL, 0, true));
    assert(zip_write_central_directory(&context));
    assert(close(fd) == 0);
    free(context.zip_entries);
    char error[256] = {};
    assert(xa_test_archive((root + "/writer-offset.zip").c_str(), error, sizeof(error)) == 0);
    puts("short reads, callback failures, Deflate block boundaries and ZIP64 writer offsets: PASS");
}
