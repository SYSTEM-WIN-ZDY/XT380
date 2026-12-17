#pragma once
#if __STDC_HOSTED__
#include <stddef.h>
#endif
#include <stdint.h>

struct PinyinLearningEntry
{
    char key[192], text[256], previous[64];
    uint32_t count, last;
};

class PinyinUserModel
{
public:
    static const unsigned CAPACITY = 1536;
    PinyinUserModel();
    ~PinyinUserModel();
    void clear();
    bool load(const void *data, size_t size);
    size_t save(void *data, size_t capacity) const;
    size_t bytes() const;
    void advance();
    bool learn(const char *key, const char *text, const char *previous);
    int score(const char *key, const char *text, const char *previous) const;
    unsigned count() const { return used; }
    const PinyinLearningEntry *entry(unsigned index) const;
    bool enabled, dirty;
private:
    PinyinLearningEntry *entries;
    uint16_t buckets[4096];
    uint32_t used, clock;
    void rebuild();
    int find(const char *key, const char *text, const char *previous) const;
    uint32_t effective(const PinyinLearningEntry &entry) const;
};
