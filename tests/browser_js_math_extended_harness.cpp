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
uint64_t random_state = UINT64_C(0x36e18cd927105a4b);

uint64_t raw(double value)
{
    uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

double value(uint64_t bits)
{
    double result;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

uint64_t random_bits()
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

void compare(const char *name, double x, double y, double actual, double expected, uint64_t tolerance)
{
    ++checks;
    if (std::isnan(expected) && std::isnan(actual)) return;
    if (raw(actual) == raw(expected)) return;
    if (std::isfinite(actual) && std::isfinite(expected) && actual != 0 && expected != 0)
    {
        auto ordered = [](double input) {
            const auto bits = raw(input);
            return bits >> 63 ? ~bits : bits | (UINT64_C(1) << 63);
        };
        const auto a = ordered(actual), b = ordered(expected);
        if ((a > b ? a - b : b - a) <= tolerance) return;
    }
    std::fprintf(stderr, "%s(%a,%a): actual=%a expected=%a raw=%016llx/%016llx\n", name, x, y,
                 actual, expected, static_cast<unsigned long long>(raw(actual)),
                 static_cast<unsigned long long>(raw(expected)));
    std::abort();
}

struct Unary
{
    const char *name;
    double (*native)(double);
    double (*reference)(double);
    uint64_t tolerance;
};

const Unary functions[] = {
    {"acos", xj380_js_acos, std::acos, 3}, {"acosh", xj380_js_acosh, std::acosh, 3},
    {"asin", xj380_js_asin, std::asin, 3}, {"asinh", xj380_js_asinh, std::asinh, 3},
    {"atan", xj380_js_atan, std::atan, 3}, {"atanh", xj380_js_atanh, std::atanh, 3},
    {"cbrt", xj380_js_cbrt, std::cbrt, 4}, {"cosh", xj380_js_cosh, std::cosh, 3},
    {"exp", xj380_js_exp, std::exp, 3}, {"expm1", xj380_js_expm1, std::expm1, 3},
    {"log", xj380_js_log, std::log, 3}, {"log10", xj380_js_log10, std::log10, 3},
    {"log1p", xj380_js_log1p, std::log1p, 3}, {"log2", xj380_js_log2, std::log2, 3},
    {"sinh", xj380_js_sinh, std::sinh, 3}, {"tanh", xj380_js_tanh, std::tanh, 3},
    {"trunc", xj380_js_trunc, std::trunc, 0}, {"round", xj380_js_round, std::round, 0},
};

void unary(double input)
{
    for (const auto &function : functions)
        compare(function.name, input, 0, function.native(input), function.reference(input), function.tolerance);
}

void binary(double y, double x)
{
    compare("atan2", y, x, xj380_js_atan2(y, x), std::atan2(y, x), 3);
    // ECMAScript Math.hypot gives infinity precedence over every NaN.
    // glibc instead propagates a signaling NaN paired with infinity; retain
    // those raw-bit cases but use the web operation's specified result.
    const double expected = std::isinf(x) || std::isinf(y) ? std::numeric_limits<double>::infinity() : std::hypot(y, x);
    compare("hypot", y, x, xj380_js_hypot(y, x), expected, 2);
}

} // namespace

int main()
{
    const double infinity = std::numeric_limits<double>::infinity();
    const double tiny = std::numeric_limits<double>::denorm_min();
    const double normal = std::numeric_limits<double>::min();
    const double largest = std::numeric_limits<double>::max();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const std::vector<double> special {
        0.0, -0.0, tiny, -tiny, normal, -normal, 0x0.fffffffffffffp-1022,
        -0x0.fffffffffffffp-1022, 0x1p-54, -0x1p-54, 0x1p-27, -0x1p-27,
        0.1, -0.1, 0.5, -0.5, 1.0, -1.0, 2.0, -2.0, 0x1p31, -0x1p31,
        0x1p52, -0x1p52, 0x1p53, -0x1p53, 1e100, -1e100, 1e300, -1e300,
        largest, -largest, -0x1.77bd7aa742109p+17, infinity, -infinity, nan,
        value(UINT64_C(0x7ff0000000000001)), value(UINT64_C(0xfff0000000000001))
    };
    for (double x : special)
    {
        unary(x);
        for (double y : special) binary(y, x);
    }
    // Representable neighbors at domain edges, cancellation points, rounding
    // transitions and exp overflow/underflow thresholds.
    for (double center : {-1.0, 1.0, -0.5, 0.5, -2.0, 2.0, 0.0, 0x1p52,
                          -0x1p52, 709.782712893384, -745.133219101941,
                          0x1p-54, -0x1p-54, 0x1p-28, -0x1p-28})
    {
        double x = center;
        for (unsigned i = 0; i < 16; ++i) x = std::nextafter(x, -infinity);
        for (unsigned i = 0; i < 33; ++i)
        {
            unary(x);
            binary(x, 1.0);
            binary(x, -1.0);
            x = std::nextafter(x, infinity);
        }
    }
    for (unsigned i = 0; i < 30000; ++i)
    {
        // Uniform raw bits cover every exponent and both signs, including
        // nonfinite representations. Domain-focused inputs ensure asin/acos,
        // log1p and expm1 do not mostly take their error/overflow branches.
        const double x = value(random_bits()), y = value(random_bits());
        unary(x);
        binary(y, x);
        const double unit = static_cast<double>(random_bits() >> 11) * 0x1p-53;
        const double signed_unit = 2 * unit - 1;
        unary(signed_unit);
        const double positive = 0.125 + unit * 15.875;
        compare("log-near-domain", positive, 0, xj380_js_log(positive), std::log(positive), 3);
        compare("log2-near-domain", positive, 0, xj380_js_log2(positive), std::log2(positive), 3);
        compare("log10-near-domain", positive, 0, xj380_js_log10(positive), std::log10(positive), 3);
        compare("acosh-domain", 1 + positive, 0, xj380_js_acosh(1 + positive), std::acosh(1 + positive), 3);
        const double exponent = signed_unit * 710;
        compare("exp-domain", exponent, 0, xj380_js_exp(exponent), std::exp(exponent), 3);
        compare("expm1-domain", exponent, 0, xj380_js_expm1(exponent), std::expm1(exponent), 3);
        const double small = signed_unit * 0x1p-26;
        compare("log1p-tiny", small, 0, xj380_js_log1p(small), std::log1p(small), 3);
        compare("expm1-tiny", small, 0, xj380_js_expm1(small), std::expm1(small), 3);
        compare("atanh-domain", signed_unit, 0, xj380_js_atanh(signed_unit), std::atanh(signed_unit), 3);
        compare("hypot-scaled", signed_unit * 1e300, positive * 1e300,
                xj380_js_hypot(signed_unit * 1e300, positive * 1e300),
                std::hypot(signed_unit * 1e300, positive * 1e300), 2);
    }
    std::printf("Browser production extended math/libm comparison: PASS (%llu checks)\n", checks);
}
