// SPDX-License-Identifier: Apache-2.0
// Linux supplies only mappings, files and the final jump. Parsing, dependency
// loading, binding, relocation, protection and lifecycle use production rtld.
#define _GNU_SOURCE
#include <sys/mman.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../OpenXJ380/include/epf_format.h"

static uint8_t *read_file(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (!file || fseek(file, 0, SEEK_END)) exit(80);
    long size = ftell(file);
    if (size < 128 || (uint64_t)size > EPF_MAX_FILE_SIZE) exit(81);
    rewind(file);
    uint8_t *data = malloc((size_t)size);
    if (!data || fread(data, (size_t)size, 1, file) != 1) exit(82);
    fclose(file);
    return data;
}

static uint64_t map_image(const uint8_t *file, int relocate)
{
    uint64_t size = epf_read_u64(file + 48), preferred = epf_read_u64(file + 32);
    unsigned count = epf_read_u32(file + 80);
    uint64_t table = epf_read_u64(file + 56);
    uint8_t *image = mmap((void *)(preferred ? preferred : 0x50000000ULL), size, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (image == MAP_FAILED)
    {
        if (preferred) exit(83);
        image = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (image == MAP_FAILED) exit(84);
    }
    for (unsigned i = 0; i < count; ++i)
    {
        const uint8_t *segment = file + table + i * 64;
        if (epf_read_u32(segment) != EPF_SEG_LOAD) continue;
        uint64_t rva = epf_read_u64(segment + 16), length = epf_read_u64(segment + 32);
        length = (length + 4095) & ~4095ULL;
        if (mprotect(image + rva, length, PROT_READ | PROT_WRITE)) exit(85);
        memcpy(image + rva, file + epf_read_u64(segment + 8), epf_read_u64(segment + 24));
    }
    if (relocate)
    {
        for (unsigned i = 0; i < count; ++i)
        {
            const uint8_t *segment = file + table + i * 64;
            if (epf_read_u32(segment) != EPF_SEG_DYNAMIC) continue;
            const uint8_t *entries = file + epf_read_u64(segment + 8);
            uint64_t rva = 0, relocations = 0;
            for (unsigned j = 0; epf_read_u32(entries + j * 16); ++j)
            {
                unsigned tag = epf_read_u32(entries + j * 16);
                if (tag == 6) rva = epf_read_u64(entries + j * 16 + 8);
                if (tag == 7) relocations = epf_read_u64(entries + j * 16 + 8);
            }
            for (uint64_t j = 0; j < relocations; ++j)
            {
                const uint8_t *record = image + rva + j * 32;
                if (epf_read_u32(record + 20) != EPF_RELOC_RELATIVE64) exit(86);
                uint64_t value = (uint64_t)image + epf_read_u64(record + 8);
                memcpy(image + epf_read_u64(record), &value, 8);
            }
        }
    }
    for (unsigned i = 0; i < count; ++i)
    {
        const uint8_t *segment = file + table + i * 64;
        if (epf_read_u32(segment) != EPF_SEG_LOAD) continue;
        unsigned flags = epf_read_u32(segment + 4);
        uint64_t length = (epf_read_u64(segment + 32) + 4095) & ~4095ULL;
        if (mprotect(image + epf_read_u64(segment + 16), length,
                     PROT_READ | ((flags & 2) ? PROT_WRITE : 0) | ((flags & 4) ? PROT_EXEC : 0))) exit(87);
    }
    return (uint64_t)image;
}

__attribute__((noreturn)) static void enter(uint64_t entry, uint64_t *stack)
{
    __asm__ volatile("mov %0, %%rsp; xor %%ebp, %%ebp; jmp *%1" : : "r"(stack), "r"(entry) : "memory");
    __builtin_unreachable();
}

int main(int argc, char **argv)
{
    if (argc < 3) return 88;
    uint8_t *file = read_file(argv[1]), *interpreter = read_file(argv[2]);
    uint64_t base = map_image(file, 0), interp_base = map_image(interpreter, 1);
    unsigned count = epf_read_u32(file + 80);
    uint64_t handoff_size = (EPF_HANDOFF_SIZE + count * 64 + 4095) & ~4095ULL;
    uint64_t *handoff = mmap(NULL, handoff_size, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (handoff == MAP_FAILED) return 89;
    uint64_t entry = base + epf_read_u64(file + 40);
    handoff[0] = EPF_HANDOFF_MAGIC; handoff[1] = 1; handoff[2] = base;
    handoff[3] = epf_read_u64(file + 48); handoff[4] = entry; handoff[5] = count;
    handoff[6] = epf_read_u64(file + 24); handoff[7] = epf_read_u64(file + 96);
    memcpy(handoff + 8, file + epf_read_u64(file + 56), count * 64);
    if (mprotect(handoff, handoff_size, PROT_READ)) return 90;
    uint64_t *stack = mmap(NULL, 1 << 20, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED) return 91;
    stack += (1 << 17) - 128;
    unsigned at = 0;
    stack[at++] = argc - 2;
    stack[at++] = (uint64_t)argv[1];
    for (int i = 3; i < argc; ++i) stack[at++] = (uint64_t)argv[i];
    stack[at++] = 0; stack[at++] = 0;
    uint64_t aux[] = {3, (uint64_t)handoff, 4, 64, 5, count, 6, 4096, 7, interp_base, 9, entry, 0, 0};
    memcpy(stack + at, aux, sizeof(aux));
    enter(interp_base + epf_read_u64(interpreter + 40), stack);
}
