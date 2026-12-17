#include "../user/browser/browser_content_encoding.h"

#include <cassert>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

static std::string read_file(const char *path)
{
    std::ifstream stream(path, std::ios::binary);
    assert(stream);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

int main(int argc, char **argv)
{
    assert(argc == 6);
    std::string body = read_file(argv[1]);
    const auto original = body;
    std::string error = "stale error";
    const auto limit = static_cast<std::size_t>(std::strtoull(argv[3], nullptr, 10));
    const bool result = browser_decode_content(body, argv[2], limit, error);
    const bool expected = std::string(argv[4]) == "ok";
    assert(result == expected);
    if (expected)
    {
        assert(error.empty());
        assert(body == read_file(argv[5]));
    }
    else
    {
        assert(!error.empty());
        assert(body == original);
    }
    std::cout << "Content decoding and original-body preservation: PASS\n";
}
