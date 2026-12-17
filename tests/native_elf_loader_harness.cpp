// SPDX-License-Identifier: Apache-2.0
// Exercise native mapping without depending on the optional EPF test suite.
#include "native_elf_loader_adapter.h"
#include "production.inc"
#include <fstream>
#include <iterator>

static File read_fixture(const char *path)
{
    std::ifstream input(path, std::ios::binary);
    assert(input);
    std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    return {bytes, bytes.size()};
}

static int load_main(File &file, pcb_t process, loaded_user_elf_t *loaded)
{
    char interpreter[256];
    ElfImageReader image(file.bytes.data(), file.size);
    int result = find_elf_interpreter(image, interpreter, sizeof(interpreter));
    if (result < 0) return result;
    assert(std::strcmp(interpreter, "/system/lib/ld-xj380-x86_64.so.1") == 0);
    return load_user_elf_image(image, process, "/native", USER_DYN_MAIN_BASE, loaded, true);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const File main_image = read_fixture(argv[1]);
    files["/native"] = main_image;
    files["/system/lib/ld-xj380-x86_64.so.1"] = read_fixture(argv[2]);
    page_directory_t image;
    process_control_block process{&image};
    loaded_user_elf_t main = {}, interpreter = {};
    assert(load_main(files["/native"], &process, &main) == 0);
    ElfVfsSource source("/system/lib/ld-xj380-x86_64.so.1");
    ElfImageReader interp_image(source.size, ElfVfsSource::read, &source);
    assert(load_user_elf_image(interp_image, &process, "/ld-xj380", USER_INTERP_BASE, &interpreter, true) == 0);
    assert(interpreter.entry > USER_INTERP_BASE && main.entry >= USER_DYN_MAIN_BASE && main.phdr);
    for (const auto &item : image.pages)
        assert(!(item.second.flags & PTE_WRITEABLE) || (item.second.flags & PTE_NO_EXECUTE));
    release(process);

    for (unsigned failure = 0; failure < 6; ++failure)
    {
        files["/native"] = main_image;
        auto *header = reinterpret_cast<Elf64_Ehdr *>(files["/native"].bytes.data());
        auto *segments = reinterpret_cast<Elf64_Phdr *>(files["/native"].bytes.data() + header->e_phoff);
        if (failure == 0) header->e_machine = EM_386;
        if (failure == 1) header->e_phentsize = 8;
        if (failure == 2)
            for (unsigned i = 0; i < header->e_phnum; ++i)
                if (segments[i].p_type == PT_LOAD && (segments[i].p_flags & PF_X)) segments[i].p_flags |= PF_W;
        if (failure == 3)
            for (unsigned i = 0; i < header->e_phnum; ++i)
                if (segments[i].p_type == PT_INTERP) --segments[i].p_filesz;
        if (failure == 4)
            for (unsigned i = 0; i < header->e_phnum; ++i)
                if (segments[i].p_type == PT_PHDR) segments[i].p_vaddr += PAGE_SIZE;
        if (failure == 5) ++header->e_phoff;
        assert(load_main(files["/native"], &process, &main) == -ENOEXEC);
        assert(image.pages.empty() && process.vma_manager.empty() && owned_frames.empty());
    }
    files["/native"] = main_image;
    for (int point = 0; point < 3; ++point)
    {
        alloc_failure = point;
        assert(load_main(files["/native"], &process, &main) == -ENOMEM);
        alloc_failure = -1;
        assert(image.pages.empty() && process.vma_manager.empty() && owned_frames.empty());
        permission_failure = point;
        assert(load_main(files["/native"], &process, &main) == -ENOMEM);
        permission_failure = -1;
        assert(image.pages.empty() && process.vma_manager.empty() && owned_frames.empty());
    }
    vma_failure = 0;
    assert(load_main(files["/native"], &process, &main) == -ENOMEM);
    vma_failure = -1;
    assert(image.pages.empty() && process.vma_manager.empty() && owned_frames.empty());
    assert(preemptions > 50 && !held_locks && scheduler_depth == 0 && active == &parent);
    puts("Native ELF mapping, W^X, real PHDRs, malformed files and allocation rollback passed");
}
