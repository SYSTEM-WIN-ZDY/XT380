#include "user_model.h"
#include <ime_utf8.h>
#include <stdlib.h>
#include <string.h>

static_assert(sizeof(PinyinLearningEntry) == 520, "Learning record layout changed");
struct ModelHeader { uint32_t magic, version, count, clock, checksum, reserved; };
static const uint32_t MODEL_MAGIC = 0x324d5950;

static uint32_t hash_bytes(const void *data, size_t size)
{
    uint32_t hash = 2166136261U;
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ p[i]) * 16777619U;
    return hash;
}

static unsigned bucket(const char *key, const char *text, const char *previous)
{
    return (hash_bytes(key, strlen(key)) ^ (hash_bytes(text, strlen(text)) * 33U) ^
            (hash_bytes(previous, strlen(previous)) * 65599U)) & 4095U;
}

PinyinUserModel::PinyinUserModel() : enabled(true), dirty(false), entries(NULL), buckets{}, used(0), clock(1)
{
    entries = (PinyinLearningEntry *)calloc(CAPACITY, sizeof(PinyinLearningEntry));
}

PinyinUserModel::~PinyinUserModel() { free(entries); }

void PinyinUserModel::clear()
{
    used = 0;
    clock = 1;
    dirty = false;
    memset(buckets, 0, sizeof(buckets));
    if (entries) memset(entries, 0, CAPACITY * sizeof(*entries));
}

void PinyinUserModel::rebuild()
{
    memset(buckets, 0, sizeof(buckets));
    for (unsigned i = 0; i < used; ++i)
    {
        unsigned slot = bucket(entries[i].key, entries[i].text, entries[i].previous);
        while (buckets[slot]) slot = (slot + 1) & 4095;
        buckets[slot] = i + 1;
    }
}

int PinyinUserModel::find(const char *key, const char *text, const char *previous) const
{
    unsigned slot = bucket(key, text, previous);
    for (unsigned probes = 0; probes < 4096 && buckets[slot]; ++probes, slot = (slot + 1) & 4095)
    {
        unsigned index = buckets[slot] - 1;
        if (!strcmp(entries[index].key, key) && !strcmp(entries[index].text, text) &&
            !strcmp(entries[index].previous, previous)) return (int)index;
    }
    return -1;
}

uint32_t PinyinUserModel::effective(const PinyinLearningEntry &entry) const
{
    uint32_t age = (clock - entry.last) / 512;
    return age >= 16 ? 0 : entry.count >> age;
}

static int boost(uint32_t count)
{
    int result = 0;
    while (count) { result += 96; count >>= 1; }
    return result > 768 ? 768 : result;
}

int PinyinUserModel::score(const char *key, const char *text, const char *previous) const
{
    if (!enabled || !entries) return 0;
    int index = find(key, text, "");
    int result = index >= 0 ? boost(effective(entries[index])) : 0;
    if (index >= 0 && clock - entries[index].last < 64) result += 48;
    if (previous && *previous)
    {
        index = find(key, text, previous);
        if (index >= 0) result += boost(effective(entries[index])) / 2;
    }
    return result;
}

void PinyinUserModel::advance()
{
    if (clock == 0xffffffffU)
    {
        // Preserve relative ages across a counter rollover.
        unsigned retained = 0;
        for (unsigned i = 0; i < used; ++i)
        {
            uint32_t count = effective(entries[i]);
            if (!count) continue;
            entries[retained] = entries[i];
            entries[retained].count = count;
            entries[retained++].last = 1;
        }
        used = retained;
        rebuild();
        clock = 1;
    }
    ++clock;
}

bool PinyinUserModel::learn(const char *key, const char *text, const char *previous)
{
    if (!enabled || !entries || !key || !text || !previous || !key[0] || !text[0] ||
        strlen(key) >= sizeof(entries[0].key) || strlen(text) >= sizeof(entries[0].text) ||
        strlen(previous) >= sizeof(entries[0].previous)) return false;
    int index = find(key, text, previous);
    if (index < 0)
    {
        if (used < CAPACITY) index = used++;
        else
        {
            index = 0;
            for (unsigned i = 1; i < used; ++i)
                if (effective(entries[i]) < effective(entries[index]) ||
                    (effective(entries[i]) == effective(entries[index]) && entries[i].last < entries[index].last))
                    index = (int)i;
        }
        memset(&entries[index], 0, sizeof(entries[index]));
        strcpy(entries[index].key, key);
        strcpy(entries[index].text, text);
        strcpy(entries[index].previous, previous);
        rebuild();
    }
    uint32_t count = effective(entries[index]);
    entries[index].count = count < 65535 ? count + 1 : 65535;
    entries[index].last = clock;
    dirty = true;
    return true;
}

const PinyinLearningEntry *PinyinUserModel::entry(unsigned index) const
{
    return entries && index < used && enabled && effective(entries[index]) ? &entries[index] : NULL;
}

size_t PinyinUserModel::bytes() const { return sizeof(ModelHeader) + used * sizeof(PinyinLearningEntry); }

size_t PinyinUserModel::save(void *data, size_t capacity) const
{
    if (!entries || capacity < bytes()) return 0;
    ModelHeader header = {MODEL_MAGIC, 1, used, clock, 0, 0};
    size_t size = used * sizeof(*entries);
    header.checksum = hash_bytes(entries, size) ^ hash_bytes(&header, sizeof(header));
    memcpy(data, &header, sizeof(header));
    memcpy((char *)data + sizeof(header), entries, size);
    return bytes();
}

bool PinyinUserModel::load(const void *data, size_t size)
{
    clear();
    if (!size) return true;
    if (!entries || !data || size < sizeof(ModelHeader)) return false;
    ModelHeader header;
    memcpy(&header, data, sizeof(header));
    if (header.magic != MODEL_MAGIC || header.version != 1 || header.count > CAPACITY || !header.clock ||
        header.reserved || size != sizeof(header) + header.count * sizeof(*entries)) return false;
    uint32_t expected = header.checksum;
    header.checksum = 0;
    const char *records = (const char *)data + sizeof(header);
    if (expected != (hash_bytes(records, size - sizeof(header)) ^ hash_bytes(&header, sizeof(header)))) return false;
    for (unsigned i = 0; i < header.count; ++i)
    {
        PinyinLearningEntry entry;
        memcpy(&entry, records + i * sizeof(entry), sizeof(entry));
        if (!memchr(entry.key, 0, sizeof(entry.key)) || !entry.key[0] ||
            !ime_utf8_valid(entry.text, sizeof(entry.text)) || !entry.text[0] ||
            !ime_utf8_valid(entry.previous, sizeof(entry.previous)) || !entry.count || entry.count > 65535 ||
            !entry.last || entry.last > header.clock) { clear(); return false; }
        for (const char *p = entry.key; *p; ++p)
            if (((*p < 'a' || *p > 'z') && *p != '\'') ||
                (*p == '\'' && (p == entry.key || !p[1] || p[-1] == '\''))) { clear(); return false; }
        for (const unsigned char *p = (const unsigned char *)entry.text; *p; ++p)
            if (*p < 32 || *p == 127) { clear(); return false; }
        entries[used++] = entry;
    }
    clock = header.clock;
    rebuild();
    dirty = false;
    return true;
}
