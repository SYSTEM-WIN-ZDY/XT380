"""Exercise the production stream-free URL resolver against URI edge cases."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class BrowserUrlTests(unittest.TestCase):
    def test_rfc_resolution_without_host_locale(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-url-") as directory:
            work = Path(directory)
            harness = work / "probe.cpp"
            harness.write_text(r'''
#include "browser_url.h"
#include <cassert>
#include <cstdio>
#include <utility>
int main()
{
    const std::string base = "http://a/b/c/d;p?q";
    const std::pair<const char *, const char *> cases[] = {
        {"g:h", "g:h"}, {"g", "http://a/b/c/g"}, {"./g", "http://a/b/c/g"},
        {"g/", "http://a/b/c/g/"}, {"/g", "http://a/g"}, {"//g", "http://g"},
        {"?y", "http://a/b/c/d;p?y"}, {"g?y", "http://a/b/c/g?y"},
        {"#s", "http://a/b/c/d;p?q#s"}, {"g#s", "http://a/b/c/g#s"},
        {"g?y#s", "http://a/b/c/g?y#s"}, {";x", "http://a/b/c/;x"},
        {"g;x", "http://a/b/c/g;x"}, {"g;x?y#s", "http://a/b/c/g;x?y#s"},
        {"", "http://a/b/c/d;p?q"}, {".", "http://a/b/c/"}, {"./", "http://a/b/c/"},
        {"..", "http://a/b/"}, {"../", "http://a/b/"}, {"../g", "http://a/b/g"},
        {"../..", "http://a/"}, {"../../", "http://a/"}, {"../../g", "http://a/g"},
        {"../../../g", "http://a/g"}, {"../../../../g", "http://a/g"},
        {"/./g", "http://a/g"}, {"/../g", "http://a/g"}, {"g.", "http://a/b/c/g."},
        {".g", "http://a/b/c/.g"}, {"g..", "http://a/b/c/g.."}, {"..g", "http://a/b/c/..g"},
        {"./../g", "http://a/b/g"}, {"./g/.", "http://a/b/c/g/"},
        {"g/./h", "http://a/b/c/g/h"}, {"g/../h", "http://a/b/c/h"},
        {"g;x=1/./y", "http://a/b/c/g;x=1/y"}, {"g;x=1/../y", "http://a/b/c/y"},
        {"g?y/./x", "http://a/b/c/g?y/./x"}, {"g?y/../x", "http://a/b/c/g?y/../x"},
        {"g#s/./x", "http://a/b/c/g#s/./x"}, {"g#s/../x", "http://a/b/c/g#s/../x"},
        {"http:g", "http:g"}, {"?", "http://a/b/c/d;p?"}, {"#", "http://a/b/c/d;p?q#"},
        {"?#", "http://a/b/c/d;p?#"}, {"%2e/%2e%2e/g", "http://a/b/c/%2e/%2e%2e/g"},
    };
    for (const auto &test : cases)
    {
        const auto actual = browser_resolve_url(base, test.first);
        if (actual != test.second)
        {
            std::fprintf(stderr, "resolve '%s': expected '%s', actual '%s'\n", test.first, test.second, actual.c_str());
            return 1;
        }
    }
    assert(browser_resolve_url("https://[::1]:8443", "?q=one") == "https://[::1]:8443?q=one");
    assert(browser_resolve_url("http://host:8080", "a") == "http://host:8080/a");
    assert(browser_resolve_url("http://host:8080/a?x#old", "") == "http://host:8080/a?x");
    assert(browser_resolve_url("http://host/a", "//[2001:db8::1]:8081/x") == "http://[2001:db8::1]:8081/x");
    assert(browser_resolve_url("http://host/a", "data:text/plain,a+b") == "data:text/plain,a+b");
    assert(browser_resolve_url("http://host/a", "https://other:443/x/../?q=#") == "https://other:443/?q=#");
    assert(browser_resolve_url("http://host/a", "/bad\r\nHeader:value").empty());
    assert(browser_resolve_url("http://host/a", "/bad\\path").empty());
    assert(browser_resolve_url("http://host/a", std::string("/bad\0path", 9)).empty());
    std::puts("browser URL resolution checks passed");
}
''')
            binary = work / "probe"
            subprocess.run(["g++", "-std=c++17", "-O1", "-g", "-fsanitize=address,undefined", "-fno-pie",
                            "-no-pie", "-static-libstdc++", "-static-libgcc", "-I", str(ROOT / "user/browser"),
                            str(harness), "-o", str(binary)], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
