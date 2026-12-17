#include "../user/browser/browser_cookies.h"
#include <cassert>
#include <cstdio>

int main()
{
    using browser_cookies::Jar;
    Jar jar;
    const std::string origin = "https://www.example.test/a/b";
    constexpr std::uint64_t now = 1700000000;
    const auto initial_generation = jar.generation(now);
    assert(jar.store(origin, "root=1; Path=/; Secure; HttpOnly", now));
    assert(jar.generation(now) > initial_generation);
    assert(jar.store(origin, "local=2", now)); // Default path is /a.
    assert(jar.header(origin, origin, true, now) == "local=2; root=1");
    assert(jar.header(origin, origin, true, now, false, true) == "local=2");
    const auto protected_generation = jar.generation(now);
    assert(!jar.store(origin, "root=stolen; Path=/; Secure", now, origin, true, false, true));
    assert(!jar.store(origin, "hidden=1; HttpOnly", now, origin, true, false, true));
    assert(jar.generation(now) == protected_generation);
    assert(jar.store(origin, "visible=js; Path=/", now, origin, true, false, true));
    assert(jar.header(origin, origin, true, now, false, true) == "local=2; visible=js");
    assert(jar.store(origin, "visible=; Path=/; Max-Age=0", now, origin, true, false, true));
    assert(jar.header("https://www.example.test/another", origin, true, now) == "root=1");
    assert(jar.header("https://sibling.example.test/a/b", origin, true, now).empty());
    assert(jar.header("http://www.example.test/a/b", origin, true, now) == "local=2");
    assert(jar.store(origin, "domain=3; Domain=.example.test; Path=/", now));
    assert(jar.header(origin, origin, true, now).find("domain=3") != std::string::npos);
    assert(jar.header("https://sibling.example.test/", origin, true, now).empty());
    assert(!jar.store(origin, "bad=1; Domain=other.test", now));
    assert(!jar.store(origin, "bad=1; Domain=example.test.", now));
    assert(!jar.store(origin, "bad=one\r\nInjected: yes", now));
    assert(!jar.store(origin, "bad name=1", now));
    assert(!jar.store(origin, "bad=1, other=2", now));

    assert(jar.store(origin, "root=gone; Path=/; Secure; Max-Age=0", now));
    assert(jar.header(origin, origin, true, now).find("root=") == std::string::npos);
    assert(jar.store(origin, "brief=1; Path=/; Max-Age=2", now));
    assert(jar.header(origin, origin, true, now + 1).find("brief=1") != std::string::npos);
    const auto before_expiry = jar.generation(now + 1);
    assert(jar.header(origin, origin, true, now + 2).find("brief=") == std::string::npos);
    assert(jar.generation(now + 2) > before_expiry);
    assert(jar.store(origin, "old=1; Expires=Wed, 09 Jun 2021 10:18:14 GMT", now));
    assert(jar.header(origin, origin, true, now).find("old=") == std::string::npos);
    assert(browser_cookies::http_date("Thu, 01 Jan 1970 00:00:00 GMT") == 1);
    assert(browser_cookies::http_date("Wed, 09 Jun 2021 10:18:14 GMT") == 1623233894);
    assert(browser_cookies::http_date("Wednesday, 09-Jun-21 10:18:14 GMT") == 1623233894);
    assert(browser_cookies::http_date("Wed Jun  9 10:18:14 2021") == 1623233894);
    assert(browser_cookies::http_date("Wed, 31 Feb 2021 10:18:14 GMT") == 0);
    assert(jar.store(origin, "precedence=1; Max-Age=2; Expires=Wed, 09 Jun 2021 10:18:14 GMT", now));
    assert(jar.header(origin, origin, true, now + 1).find("precedence=1") != std::string::npos);
    assert(jar.header(origin, origin, true, now + 2).find("precedence=") == std::string::npos);

    jar.clear();
    assert(!jar.store(origin, "persistent=1; Max-Age=60", 0));
    assert(jar.store(origin, "persistent=1; Max-Age=60", now));
    assert(jar.header(origin, origin, true, 0).empty());
    jar.clear();
    assert(jar.store(origin, "lax=1; Path=/", now));
    assert(jar.store(origin, "strict=2; Path=/; SameSite=Strict", now));
    assert(jar.store(origin, "none=3; Path=/; SameSite=None; Secure", now));
    const std::string other = "https://other.test/";
    assert(jar.header(origin, other, false, now) == "none=3");
    assert(jar.header(origin, other, true, now) == "lax=1; none=3");
    assert(jar.header(origin, origin, true, now, true) == "lax=1; none=3");
    assert(!jar.store(origin, "cross=4; Path=/", now, other, false));
    assert(jar.store(origin, "cross=4; SameSite=None; Secure; Path=/", now, other, false));
    assert(!jar.store(origin, "unsafe=1; SameSite=None", now));
    assert(!jar.store("http://www.example.test/", "bad=1; Secure", now));

    jar.clear();
    assert(!jar.store(origin, "__Secure-token=1", now));
    assert(jar.store(origin, "__Secure-token=1; Secure", now));
    assert(!jar.store("https://www.example.test/", "__Host-token=1; Secure", now));
    assert(!jar.store(origin, "__Host-token=1; Secure", now)); // Default path is /a.
    assert(!jar.store(origin, "__Host-token=1; Secure; Path=/; Domain=www.example.test", now));
    assert(jar.store(origin, "__Host-token=1; Secure; Path=/", now));
    assert(!jar.store("http://www.example.test/", "__Host-token=gone; Path=/; Max-Age=0", now));
    assert(jar.header("https://www.example.test/", origin, true, now).find("__Host-token=1") != std::string::npos);

    jar.clear();
    for (unsigned int i = 0; i < 100; ++i)
        assert(jar.store(origin, "c" + std::to_string(i) + "=1; Path=/", now));
    const auto bounded = jar.header(origin, origin, true, now);
    assert(bounded.find("c0=") == std::string::npos && bounded.find("c99=1") != std::string::npos);
    assert(std::count(bounded.begin(), bounded.end(), '=') == 50);
    std::puts("browser cookies: host/path scope, expiry, SameSite, secure prefixes and bounded storage PASS");
}
