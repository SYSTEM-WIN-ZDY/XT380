"""Keep browser retries bounded and limited to transient transport failures."""

from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class BrowserRetryTests(unittest.TestCase):
    def test_retry_policy_and_budget(self):
        sdk = (ROOT / "user/xapi/include/xtls.h").read_text()
        failure_definitions = "\n".join(re.findall(r"^#define XTLS_FAILURE_.*$", sdk, re.MULTILINE))
        self.assertIn("XTLS_FAILURE_TRANSPORT", failure_definitions)
        with tempfile.TemporaryDirectory(prefix="xj380-browser-retry-") as directory:
            work = Path(directory)
            harness = work / "probe.cpp"
            harness.write_text(failure_definitions + r'''
#include "browser_retry.h"
#include <cassert>
#include <climits>
#include <cstdio>

int main()
{
    static_assert(XTLS_FAILURE_NONE == 0U, "browser bridge TLS ABI changed");
    static_assert(XTLS_FAILURE_TRANSPORT == 6U, "browser bridge TLS ABI changed");
    const long long temporary_errors[] = {-104, -110, -103, -32, -100, -101, -111, -113};
    const unsigned permanent_tls_failures[] = {
        XTLS_FAILURE_TRUST, XTLS_FAILURE_VERIFY, XTLS_FAILURE_ENTROPY,
        XTLS_FAILURE_CLOCK, XTLS_FAILURE_PROTOCOL, 7U, UINT_MAX,
    };
    for (long long error : temporary_errors)
    {
        assert(browser_should_retry(error, XTLS_FAILURE_NONE));
        assert(browser_should_retry(error, XTLS_FAILURE_TRANSPORT));
        for (unsigned failure : permanent_tls_failures)
            assert(!browser_should_retry(error, failure));
    }
    for (long long error = -4095; error <= 0; ++error)
    {
        bool expected = false;
        for (long long temporary : temporary_errors)
            if (error == temporary) expected = true;
        assert(browser_should_retry(error, XTLS_FAILURE_NONE) == expected);
        assert(browser_should_retry(error, XTLS_FAILURE_TRANSPORT) == expected);
    }
    const long long non_errors[] = {1, 104, LLONG_MIN, LLONG_MAX};
    for (long long value : non_errors)
        assert(!browser_should_retry(value, XTLS_FAILURE_NONE));

    assert(!browser_should_retry(-125, XTLS_FAILURE_NONE)); // Cancelled navigation.
    assert(!browser_should_retry(-90, XTLS_FAILURE_NONE));  // Response size limit.
    assert(!browser_should_retry(-71, XTLS_FAILURE_TRANSPORT)); // Invalid protocol/framing.
    assert(browser_retry_delay_ms(0) == 2000U);
    assert(browser_retry_delay_ms(1) == 5000U);
    assert(browser_retry_delay_ms(2) == 0U);
    assert(browser_retry_delay_ms(UINT_MAX) == 0U);
    unsigned retries = 0, total_delay = 0;
    while (unsigned delay = browser_retry_delay_ms(retries))
    {
        total_delay += delay;
        ++retries;
        assert(retries <= 2);
    }
    assert(retries == 2 && total_delay == 7000U);
    std::puts("browser retry policy checks passed");
}
''')
            binary = work / "probe"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2",
                            "-I", str(ROOT / "user/browser"), str(harness), "-o", str(binary)],
                           check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
