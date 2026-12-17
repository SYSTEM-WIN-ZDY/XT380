// SPDX-License-Identifier: Apache-2.0
#include "./include/xlaunch.h"
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace {
// Only bounded metadata is read: a desktop click must not load an entire
// Electron executable just to choose its launch environment. These layouts
// are ELF64 little endian, matching the loader's supported architecture.
struct ExecHeader
{
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, programs, sections;
    uint32_t flags;
    uint16_t size, program_size, program_count, section_size, section_count, names;
};
struct ExecProgram
{
    uint32_t type, flags;
    uint64_t offset, address, physical, bytes, memory, alignment;
};
struct ExecSection
{
    uint32_t name, type;
    uint64_t flags, address, offset, bytes;
    uint32_t link, info;
    uint64_t alignment, entry_size;
};
struct ExecSymbol
{
    uint32_t name;
    uint8_t info, other;
    uint16_t section;
    uint64_t value, bytes;
};
static_assert(sizeof(ExecHeader) == 64 && sizeof(ExecProgram) == 56 &&
              sizeof(ExecSection) == 64 && sizeof(ExecSymbol) == 24, "ELF64 metadata layout");

struct ExecReader
{
    int fd, error;
    uint64_t size;
    size_t budget;

    bool range(uint64_t offset, uint64_t length) const
    {
        return offset <= size && length <= size - offset;
    }

    bool read(uint64_t offset, void *data, size_t length)
    {
        if (!range(offset, length) || length > budget)
        {
            error = -ENOEXEC;
            return false;
        }
        budget -= length;
        if (lseek(fd, offset, SEEK_SET) < 0) { error = -errno; return false; }
        size_t done = 0;
        while (done < length)
        {
            ssize_t got = ::read(fd, static_cast<char *>(data) + done, length - done);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) { error = got < 0 ? -errno : -ENOEXEC; return false; }
            done += size_t(got);
        }
        return true;
    }

    bool note(uint64_t offset, uint64_t length)
    {
        if (!range(offset, length)) { error = -ENOEXEC; return false; }
        uint64_t end = offset + length;
        while (end - offset >= 12)
        {
            uint32_t fields[3];
            if (!read(offset, fields, sizeof(fields))) return false;
            offset += 12;
            uint64_t names = (uint64_t(fields[0]) + 3) & ~3ULL;
            uint64_t bytes = (uint64_t(fields[1]) + 3) & ~3ULL;
            if (names > end - offset || bytes > end - offset - names) { error = -ENOEXEC; return false; }
            if (fields[0] == 6 && fields[1] == 4 && fields[2] == 0x58454e56)
            {
                char name[6];
                uint32_t version;
                if (!read(offset, name, sizeof(name)) || !read(offset + names, &version, sizeof(version))) return false;
                if (!memcmp(name, "XJ380", 6) && version == 1) return true;
            }
            offset += names + bytes;
        }
        return false;
    }
};

int probe_elf(ExecReader &reader)
{
    ExecHeader header;
    if (!reader.read(0, &header, sizeof(header))) return reader.error;
    if (header.ident[4] != 2 || header.ident[5] != 1 || header.ident[6] != 1 || header.machine != 62 ||
        header.version != 1 || header.size != sizeof(header) || (header.type != 2 && header.type != 3) ||
        !header.entry || header.program_size != sizeof(ExecProgram) || !header.program_count ||
        header.program_count > 4096 || !reader.range(header.programs, uint64_t(header.program_count) * sizeof(ExecProgram)))
        return -ENOEXEC;
    bool native = false, executable = false, interpreter = false;
    uint64_t jump_target = 0;
    for (unsigned index = 0; index < header.program_count; ++index)
    {
        ExecProgram program;
        if (!reader.read(header.programs + index * sizeof(program), &program, sizeof(program))) return reader.error;
        if (!reader.range(program.offset, program.bytes)) return -ENOEXEC;
        if (program.type == 3)
        {
            char path[256];
            if (interpreter || program.bytes < 2 || program.bytes >= sizeof(path)) return -ENOEXEC;
            if (!reader.read(program.offset, path, size_t(program.bytes))) return reader.error;
            if (path[program.bytes - 1] || memchr(path, 0, size_t(program.bytes - 1)) || path[0] != '/')
                return -ENOEXEC;
            interpreter = true;
            native |= !strcmp(path, "/system/lib/ld-xj380-x86_64.so.1");
        }
        if (program.type == 4) native |= reader.note(program.offset, program.bytes);
        if (reader.error) return reader.error;
        if (program.type == 1 && (program.flags & 1) && header.entry >= program.address &&
            header.entry - program.address < program.bytes)
        {
            executable = true;
            uint64_t displacement = header.entry - program.address;
            uint8_t entry[9] = {};
            size_t count = program.bytes - displacement < sizeof(entry) ? size_t(program.bytes - displacement) : sizeof(entry);
            if (!reader.read(program.offset + displacement, entry, count)) return reader.error;
            unsigned prefix = count >= 4 && !memcmp(entry, "\xf3\x0f\x1e\xfa", 4) ? 4 : 0;
            if (count - prefix >= 5 && entry[prefix] == 0xe9)
            {
                int32_t relative;
                memcpy(&relative, entry + prefix + 1, sizeof(relative));
                jump_target = header.entry + prefix + 5 + int64_t(relative);
            }
            else if (count - prefix >= 2 && entry[prefix] == 0xeb)
                jump_target = header.entry + prefix + 2 + int64_t(int8_t(entry[prefix + 1]));
        }
    }
    if (!executable) return -ENOEXEC; // A shared library is not a desktop application.
    if (native) return XLAUNCH_NATIVE;
    if (header.section_count)
    {
        if (header.section_size != sizeof(ExecSection) || header.section_count > 4096 ||
            !reader.range(header.sections, uint64_t(header.section_count) * sizeof(ExecSection))) return -ENOEXEC;
        for (unsigned index = 0; index < header.section_count; ++index)
        {
            ExecSection section;
            if (!reader.read(header.sections + index * sizeof(section), &section, sizeof(section))) return reader.error;
            if (section.type == 7 && reader.note(section.offset, section.bytes)) return XLAUNCH_NATIVE;
            if (reader.error) return reader.error;
            if (section.type != 2) continue;
            if (section.entry_size != sizeof(ExecSymbol) || section.bytes % sizeof(ExecSymbol) ||
                section.link >= header.section_count || section.bytes > 16 * 1024 * 1024) return -ENOEXEC;
            ExecSection strings;
            if (!reader.read(header.sections + section.link * sizeof(strings), &strings, sizeof(strings))) return reader.error;
            if (strings.type != 3 || !reader.range(strings.offset, strings.bytes)) return -ENOEXEC;
            // Legacy native executables have xapi_start at the actual entry
            // (or the entry jumps to it), exactly as in environment_elf.cpp.
            ExecSymbol symbols[128];
            for (uint64_t offset = 0; offset < section.bytes;)
            {
                size_t bytes = section.bytes - offset < sizeof(symbols) ? size_t(section.bytes - offset) : sizeof(symbols);
                if (!reader.read(section.offset + offset, symbols, bytes)) return reader.error;
                for (size_t i = 0; i < bytes / sizeof(ExecSymbol); ++i)
                {
                    const ExecSymbol &symbol = symbols[i];
                    if (!symbol.section || (symbol.info & 15) != 2 ||
                        (symbol.value != header.entry && (!jump_target || symbol.value != jump_target))) continue;
                    if (symbol.name > strings.bytes || strings.bytes - symbol.name < 11) continue;
                    char name[11];
                    if (!reader.read(strings.offset + symbol.name, name, sizeof(name))) return reader.error;
                    if (!memcmp(name, "xapi_start", sizeof(name))) return XLAUNCH_NATIVE;
                }
                offset += bytes;
            }
        }
    }
    return interpreter || header.ident[7] == 0 || header.ident[7] == 3 ? XLAUNCH_LINUX : -ENOEXEC;
}

// Little-endian PE32+ metadata. Only inspect the fixed headers and section
// table here. Mapping sections and resolving directories is Wine's job.
struct PeHeader
{
    uint32_t signature;
    uint16_t machine, section_count;
    uint32_t timestamp, symbols, symbol_count;
    uint16_t optional_size, flags;
};
struct PeOptional
{
    uint16_t magic, linker;
    uint32_t code, initialized, uninitialized, entry, code_base;
    uint64_t image_base;
    uint32_t section_alignment, file_alignment;
    uint16_t versions[6];
    uint32_t reserved, image_size, headers_size, checksum;
    uint16_t subsystem, dll_flags;
    uint64_t stack_reserve, stack_commit, heap_reserve, heap_commit;
    uint32_t loader_flags, directories;
};
struct PeSection
{
    char name[8];
    uint32_t memory, address, bytes, offset, relocations, lines;
    uint16_t relocation_count, line_count;
    uint32_t flags;
};
static_assert(sizeof(PeHeader) == 24 && sizeof(PeOptional) == 112 && sizeof(PeSection) == 40, "PE32+ metadata layout");

int probe_pe(ExecReader &reader)
{
    uint32_t offset;
    if (!reader.read(0x3c, &offset, sizeof(offset))) return reader.error;
    if (offset < 64 || offset > 0x7fffffff) return -ENOEXEC;
    PeHeader header;
    if (!reader.read(offset, &header, sizeof(header))) return reader.error;
    // AMD64 executable, excluding DLLs, system images and 32-bit machines.
    if (header.signature != 0x00004550 || header.machine != 0x8664 || !(header.flags & 0x0002) ||
        (header.flags & (0x2000 | 0x1000 | 0x0100)) || !header.section_count || header.section_count > 96 ||
        header.optional_size < sizeof(PeOptional)) return -ENOEXEC;
    PeOptional image;
    uint64_t optional = uint64_t(offset) + sizeof(header);
    if (!reader.read(optional, &image, sizeof(image))) return reader.error;
    uint64_t table = optional + header.optional_size;
    size_t table_size = header.section_count * sizeof(PeSection);
    uint32_t file = image.file_alignment, section = image.section_alignment;
    if (image.magic != 0x20b || (image.subsystem != 2 && image.subsystem != 3) ||
        image.directories > (header.optional_size - sizeof(image)) / 8 ||
        !image.entry || image.entry >= image.image_size || image.image_base % 65536 ||
        file < 512 || file > 65536 || (file & (file - 1)) || section < file || (section & (section - 1)) ||
        (section < 4096 && section != file) || image.image_size % section || image.headers_size % file ||
        image.headers_size < table + table_size || image.headers_size > reader.size ||
        image.headers_size > image.image_size) return -ENOEXEC;

    PeSection sections[96];
    if (!reader.read(table, sections, table_size)) return reader.error;
    bool executable = false;
    uint64_t next_address = image.headers_size;
    for (unsigned i = 0; i < header.section_count; ++i)
    {
        const PeSection &part = sections[i];
        uint64_t memory = part.memory ? part.memory : part.bytes;
        if (part.address % section || part.address < next_address || part.address + memory > image.image_size)
            return -ENOEXEC;
        next_address = part.address + memory;
        if (!part.bytes) continue;
        if (part.offset < image.headers_size || part.offset % file || part.bytes % file ||
            !reader.range(part.offset, part.bytes)) return -ENOEXEC;
        for (unsigned j = 0; j < i; ++j)
        {
            const PeSection &other = sections[j];
            if (other.bytes && part.offset < uint64_t(other.offset) + other.bytes &&
                other.offset < uint64_t(part.offset) + part.bytes) return -ENOEXEC;
        }
        // An entry point in zero-fill or file padding is not executable code.
        if ((part.flags & 0x20000000) && image.entry >= part.address &&
            image.entry - part.address < memory && image.entry - part.address < part.bytes) executable = true;
    }
    return executable ? XLAUNCH_WINDOWS : -ENOEXEC;
}

int probe_path(const char *path, unsigned depth);

int probe_fd(int fd, unsigned depth, bool windows)
{
    struct stat info = {};
    if (fstat(fd, &info) < 0) return -errno;
    if (!S_ISREG(info.st_mode) || info.st_size < 4) return windows ? -ENOEXEC : XLAUNCH_DOCUMENT;
    ExecReader reader{fd, 0, uint64_t(info.st_size), 32 * 1024 * 1024};
    uint8_t magic[4];
    if (!reader.read(0, magic, sizeof(magic))) return reader.error;
    // A Windows program cannot serve as the interpreter for a Linux script.
    if (windows) return !depth && !memcmp(magic, "MZ", 2) ? probe_pe(reader) : -ENOEXEC;
    if (!memcmp(magic, "\177ELF", 4)) return probe_elf(reader);
    if (!memcmp(magic, "$EPF", 4)) return reader.size >= 64 ? XLAUNCH_NATIVE : -ENOEXEC;
    if (magic[0] != '#' || magic[1] != '!') return XLAUNCH_DOCUMENT;
    char line[256] = {};
    size_t length = reader.size < sizeof(line) - 1 ? size_t(reader.size) : sizeof(line) - 1;
    if (!reader.read(0, line, length)) return reader.error;
    char *end = static_cast<char *>(memchr(line, '\n', length));
    if (!end && reader.size > length) return -ENOEXEC;
    if (end) *end = 0;
    char *interpreter = line + 2;
    while (*interpreter == ' ' || *interpreter == '\t') ++interpreter;
    end = interpreter;
    while (*end && *end != ' ' && *end != '\t' && *end != '\r') ++end;
    *end = 0;
    if (*interpreter != '/') return -ENOEXEC;
    int kind = probe_path(interpreter, depth + 1);
    return kind == XLAUNCH_DOCUMENT ? -ENOEXEC : kind;
}

int probe_path(const char *path, unsigned depth)
{
    if (!path || !*path) return -EINVAL;
    if (depth > 4) return -ELOOP;
    // A FIFO must not block the desktop while we inspect its type.
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -errno;
    const char *extension = strrchr(path, '.');
    int result = probe_fd(fd, depth, extension && !strcasecmp(extension, ".exe"));
    close(fd);
    return result;
}
} // namespace

extern "C" int xj380_probe_executable(const char *path)
{
    return probe_path(path, 0);
}
