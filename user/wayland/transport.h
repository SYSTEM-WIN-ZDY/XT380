// XJ380 product transport for the portable Wayland protocol core.
#pragma once

#if __STDC_HOSTED__
#include <stddef.h>
#endif
#include <stdint.h>
#include <string.h>

namespace native_wayland
{
struct Transport
{
    void *context;
    int (*duplicate)(void *, int);
    void (*close)(void *, int);
    int64_t (*send)(void *, const void *, size_t, int);
};

// Stream bytes and descriptors have independent ownership. Attach a descriptor
// only to the first byte of its event, then retire it after any positive send.
// A partial send must never send that descriptor a second time.
struct OutputQueue
{
    static constexpr size_t capacity = 256 * 1024;
    static constexpr unsigned descriptor_limit = 32;
    struct Descriptor { size_t offset; int fd; };
    size_t begin = 0, end = 0;
    unsigned descriptor_count = 0;
    Descriptor descriptors[descriptor_limit];
    uint8_t bytes[capacity];

    bool append(const Transport &transport, const void *data, size_t size, int fd = -1)
    {
        if (!data || !size || size > capacity - (end - begin) ||
            (fd >= 0 && descriptor_count == descriptor_limit)) return false;
        int owned = fd >= 0 ? transport.duplicate(transport.context, fd) : -1;
        if (fd >= 0 && owned < 0) return false;
        if (size > capacity - end)
        {
            memmove(bytes, bytes + begin, end - begin);
            for (unsigned index = 0; index < descriptor_count; ++index) descriptors[index].offset -= begin;
            end -= begin;
            begin = 0;
        }
        if (fd >= 0) descriptors[descriptor_count++] = {end, owned};
        memcpy(bytes + end, data, size);
        end += size;
        return true;
    }

    bool flush(const Transport &transport)
    {
        if (begin == end) return true;
        size_t limit = end;
        int fd = -1;
        if (descriptor_count)
        {
            if (descriptors[0].offset > begin) limit = descriptors[0].offset;
            else
            {
                fd = descriptors[0].fd;
                if (descriptor_count > 1) limit = descriptors[1].offset;
            }
        }
        int64_t written = transport.send(transport.context, bytes + begin, limit - begin, fd);
        if (written == -11 || written == -4) return true; // EAGAIN / EINTR retain all ownership.
        if (written <= 0 || uint64_t(written) > limit - begin) return false;
        if (fd >= 0)
        {
            transport.close(transport.context, fd);
            --descriptor_count;
            memmove(descriptors, descriptors + 1, descriptor_count * sizeof(Descriptor));
        }
        begin += size_t(written);
        if (begin == end) begin = end = 0;
        return true;
    }

    void reset(const Transport &transport)
    {
        for (unsigned index = 0; index < descriptor_count; ++index)
            transport.close(transport.context, descriptors[index].fd);
        begin = end = descriptor_count = 0;
    }
};
} // namespace native_wayland
