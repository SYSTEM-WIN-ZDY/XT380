#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdint.h>
#include <stdio.h>

#ifdef XJ380
#include <xtuiapi.h>
#endif

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

enum
{
    PI_DECIMAL_DIGITS = 16000,
    PI_GUARD_DIGITS   = 16,
    // The two extra passes account for the leading zero and integer digit.
    SPIGOT_PASSES     = PI_DECIMAL_DIGITS + PI_GUARD_DIGITS + 2,
    SPIGOT_CELLS      = SPIGOT_PASSES * 10 / 3 + 1,
    PREVIEW_DIGITS    = 48,
};

_Static_assert(PI_DECIMAL_DIGITS > 0, "pi must have at least one fractional digit");
_Static_assert(SPIGOT_CELLS <= 0xffffffffU / 40, "spigot dividend must fit in uint32_t");

static int output_line(FILE *stream, const char *line)
{
#ifdef XJ380
    // SpaceTerminal children use XAPI output. Busyterm and its shell use fds.
    if (enter_syscall(SXAH_CHECK_TERMINAL_INIT_STATUS, 0, 0, 0, 0, 0, 0) == 1)
    {
        xapi_Output((char *)line);
        return 1;
    }
#endif
    return fputs(line, stream) != EOF && fflush(stream) == 0;
}

static int monotonic_us(uint64_t *timestamp)
{
#ifdef _WIN32
    LARGE_INTEGER ticks, frequency;
    if (!QueryPerformanceFrequency(&frequency) || !QueryPerformanceCounter(&ticks)) return 0;
    const uint64_t count = (uint64_t)ticks.QuadPart;
    const uint64_t rate  = (uint64_t)frequency.QuadPart;
    *timestamp = count / rate * 1000000ULL + count % rate * 1000000ULL / rate;
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    *timestamp = (uint64_t)now.tv_sec * 1000000ULL + (uint64_t)now.tv_nsec / 1000;
#endif
    return 1;
}

static unsigned calculate_pi(char *digits)
{
    static uint32_t remainder[SPIGOT_CELLS];
    for (uint32_t i = 0; i < SPIGOT_CELLS; ++i) remainder[i] = 2;

    unsigned written = 0, pending_digit = 0, pending_nines = 0;
    for (unsigned pass = 0; pass < SPIGOT_PASSES; ++pass)
    {
        // Rabinowitz-Wagon spigot: multiply the mixed-radix remainder by ten
        // and normalize the columns from right to left.
        uint32_t carry = 0;
        for (uint32_t column = SPIGOT_CELLS; column != 0; --column)
        {
            const uint32_t dividend = 10 * remainder[column - 1] + carry * column;
            const uint32_t radix    = 2 * column - 1;
            remainder[column - 1]   = dividend % radix;
            carry                   = dividend / radix;
        }
        remainder[0] = carry % 10;
        const unsigned next_digit = carry / 10;
        if (next_digit == 9)
        {
            ++pending_nines;
            continue;
        }

        // A candidate of ten carries through any run of nines. Emit only
        // settled digits and leave the final pending digits in the guard region.
        const int overflow = next_digit == 10;
        digits[written++]  = (char)('0' + pending_digit + overflow);
        for (; pending_nines != 0; --pending_nines) digits[written++] = overflow ? '0' : '9';
        pending_digit = overflow ? 0 : next_digit;
    }
    return written;
}

int main(int argc, char *argv[], char *envp[])
{
    (void)argc;
    (void)argv;
    (void)envp;

    static char digits[SPIGOT_PASSES];
    uint64_t    start, end;
    if (!monotonic_us(&start))
    {
        output_line(stderr, "super_pi: cannot read monotonic clock\n");
        return 1;
    }
    const unsigned written = calculate_pi(digits);
    if (!monotonic_us(&end) || end < start)
    {
        output_line(stderr, "super_pi: cannot measure elapsed time\n");
        return 1;
    }
    if (written < PI_DECIMAL_DIGITS + 2)
    {
        output_line(stderr, "super_pi: insufficient finalized digits\n");
        return 1;
    }

    // Hash the integer and fractional digits, skipping the spigot's leading zero.
    uint64_t checksum = 14695981039346656037ULL;
    for (unsigned i = 1; i < PI_DECIMAL_DIGITS + 2; ++i)
    {
        checksum ^= (unsigned char)digits[i];
        checksum *= 1099511628211ULL;
    }

    const int preview = PI_DECIMAL_DIGITS < PREVIEW_DIGITS ? PI_DECIMAL_DIGITS : PREVIEW_DIGITS;
    char      line[160];
    const int length = snprintf(line, sizeof(line), "super_pi digits=%u elapsed_us=%llu fnv1a64=%016llx pi=%c.%.*s%s\n",
                                (unsigned)PI_DECIMAL_DIGITS, (unsigned long long)(end - start),
                                (unsigned long long)checksum, digits[1], preview, digits + 2,
                                preview < PI_DECIMAL_DIGITS ? "..." : "");
    if (length < 0 || (size_t)length >= sizeof(line)) return 1;
    return output_line(stdout, line) ? 0 : 1;
}
