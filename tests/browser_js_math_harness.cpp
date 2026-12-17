#include "../user/browser/browser_js_math.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace
{

unsigned long long checks;
uint64_t state = UINT64_C(0x8756a9ca54038e01);

uint64_t bits(double value)
{
    uint64_t result;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}

double from_bits(uint64_t value)
{
    double result;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}

uint64_t next()
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

void compare(const char *name, double x, double y, double actual, double expected, uint64_t tolerance)
{
    ++checks;
    if (std::isnan(expected) && std::isnan(actual)) return;
    if (bits(actual) == bits(expected)) return;
    auto ordered = [](double value) {
        const auto raw = bits(value);
        return raw >> 63 ? ~raw : raw | (UINT64_C(1) << 63);
    };
    if (std::isfinite(actual) && std::isfinite(expected) && actual != 0 && expected != 0)
    {
        const auto a = ordered(actual), b = ordered(expected);
        if ((a > b ? a - b : b - a) <= tolerance) return;
    }
    std::fprintf(stderr, "%s(%a,%a): actual=%a expected=%a bits=%016llx/%016llx\n", name, x, y,
                 actual, expected, static_cast<unsigned long long>(bits(actual)),
                 static_cast<unsigned long long>(bits(expected)));
    std::abort();
}

void unary(double x)
{
    compare("tan", x, 0, xj380_js_tan(x), std::tan(x), 2);
    compare("sin", x, 0, xj380_js_sin(x), std::sin(x), 2);
    compare("cos", x, 0, xj380_js_cos(x), std::cos(x), 2);
    compare("floor", x, 0, xj380_js_floor(x), std::floor(x), 0);
    compare("ceil", x, 0, xj380_js_ceil(x), std::ceil(x), 0);
    compare("sqrt", x, 0, xj380_js_sqrt(x), std::sqrt(x), 0);
    compare("fabs", x, 0, xj380_js_fabs(x), std::fabs(x), 0);
}

void binary(double x, double y)
{
    compare("fmod", x, y, xj380_js_fmod(x, y), std::fmod(x, y), 0);
    compare("pow", x, y, xj380_js_pow(x, y), std::pow(x, y), 2);
}

} // namespace

int main()
{
    // The first input reproduced a real guest hang before the dedicated math
    // implementation. The host runner imposes a timeout on this exact code.
    unary(-1e300);
    const double infinity = std::numeric_limits<double>::infinity();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double tiny = std::numeric_limits<double>::denorm_min();
    const double largest = std::numeric_limits<double>::max();
    const std::vector<double> edge = {
        0.0, -0.0, tiny, -tiny, std::numeric_limits<double>::min(), -std::numeric_limits<double>::min(),
        0x0.fffffffffffffp-1022, 0x1p-27, -0x1p-27, 0.1, -0.1, 0.5, -0.5, 1, -1, 2, -2,
        3, -3, 0x1p52, -0x1p52, 0x1p53, -0x1p53, 1e20, -1e20, 1e100, -1e100, 1e300, -1e300,
        largest, -largest, infinity, -infinity, nan
    };
    for (double x : edge)
    {
        unary(x);
        for (double y : edge) binary(x, y);
        for (int exponent : {-2147483647 - 1, -4096, -1075, -1074, -1023, -1, 0, 1, 1023, 1024, 4096, 2147483647})
            compare("scalbn", x, exponent, xj380_js_scalbn(x, exponent), std::scalbn(x, exponent), 0);
    }
    // Adjacent representable values around small and large tangent poles
    // exercise cancellation and both the medium and multiword reducers.
    const double pi = 0x1.921fb54442d18p+1;
    for (double multiple : {0.5, 1.5, 3.5, 31.5, 1048575.5, 0x1p40, 0x1p500, 0x1p1000})
    {
        const double center = pi * multiple;
        for (double sign : {-1.0, 1.0})
        {
            double x = sign * center;
            for (int i = 0; i < 8; ++i) x = std::nextafter(x, -infinity);
            for (int i = 0; i < 17; ++i) { unary(x); x = std::nextafter(x, infinity); }
        }
    }
    for (unsigned i = 0; i < 30000; ++i)
    {
        const double x = from_bits(next()), y = from_bits(next());
        unary(x);
        binary(x, y);
        const int exponent = static_cast<int>(next() % 8193) - 4096;
        compare("scalbn", x, exponent, xj380_js_scalbn(x, exponent), std::scalbn(x, exponent), 0);
        // Positive bases near one with noninteger exponents stress the pow
        // tables rather than mostly testing domain errors and overflow.
        const double base = 0.125 + double(next() % 65536) / 32768;
        const double power = double(int(next() % 8193) - 4096) / 16;
        binary(base, power);
    }
    std::printf("Browser production math/libm comparison: PASS (%llu checks)\n", checks);
}
