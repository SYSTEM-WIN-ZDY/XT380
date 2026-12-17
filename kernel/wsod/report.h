#pragma once
#include <stdint.h>

namespace wsod_report {
constexpr unsigned capacity = 256 * 1024;
struct Envelope
{
    char          magic[16];
    uint32_t      version, length, checksum;
    char          stamp[15];
    unsigned char reserved[469];
};
static_assert(sizeof(Envelope) == 512, "one-sector crash commit");
inline uint32_t checksum(const void *input, unsigned length)
{
    const unsigned char *p      = (const unsigned char *)input;
    uint32_t             result = 2166136261U;
    for (unsigned i = 0; i < length; ++i)
        result = (result ^ p[i]) * 16777619U;
    return result;
}
inline bool valid(const Envelope &header, const void *data)
{
    const char magic[] = "XJ380-WSOD-v1";
    for (unsigned i = 0; i < sizeof(magic); ++i)
        if (header.magic[i] != magic[i]) return false;
    for (unsigned i = 0; i < 14; ++i)
        if (header.stamp[i] < '0' || header.stamp[i] > '9') return false;
    return !header.stamp[14] && header.version == 1 && header.length && header.length <= capacity &&
           checksum(data, header.length) == header.checksum;
}
struct Writer
{
    char    *buffer;
    unsigned capacity, size = 0;
    bool     truncated = false;
    void     byte(char value)
    {
        if (size < capacity)
            buffer[size++] = value;
        else
            truncated = true;
    }
    void text(const char *value)
    {
        if (value)
            for (unsigned i = 0; value[i]; ++i)
                byte(value[i]);
    }
    void hex(uint64_t value)
    {
        text("0x");
        for (int shift = 60; shift >= 0; shift -= 4)
            byte("0123456789abcdef"[(value >> shift) & 15]);
    }
    void number(uint64_t value)
    {
        char     digits[20];
        unsigned length = 0;
        do
        {
            digits[length++]  = '0' + value % 10;
            value            /= 10;
        } while (value);
        while (length)
            byte(digits[--length]);
    }
    void field(const char *name, uint64_t value)
    {
        text(name);
        text("=");
        hex(value);
        text("\n");
    }
    void finish()
    {
        if (!truncated) return;
        const char         marker[] = "\n[report truncated: fixed capacity reached]\n";
        constexpr unsigned length   = sizeof(marker) - 1;
        if (capacity >= length)
            for (unsigned i = 0; i < length; ++i)
                buffer[capacity - length + i] = marker[i];
    }
};
} // namespace wsod_report
