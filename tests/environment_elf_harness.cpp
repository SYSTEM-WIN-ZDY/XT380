#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <fstream>
#include <iterator>
#include <vector>
#include "environment_api.inc"
#include "environment_elf.inc"

int main(int argc, char **argv)
{
    assert(argc == 6);
    for (int i = 1; i < argc; ++i)
    {
        std::ifstream input(argv[i], std::ios::binary);
        std::vector<char> image((std::istreambuf_iterator<char>(input)), {});
        assert(image.size() > sizeof(Elf64_Ehdr));
        bool expected = i != 5;
        assert(environment_elf_native_entry(image.data(), image.size()) == expected);
        if (i == 1)
        {
            assert(!environment_elf_native_entry(image.data(), 10));
            auto *header = reinterpret_cast<Elf64_Ehdr *>(image.data());
            header->e_phoff = UINT64_MAX;
            header->e_shoff = UINT64_MAX;
            assert(!environment_elf_native_entry(image.data(), image.size()));
        }
    }
    return 0;
}
