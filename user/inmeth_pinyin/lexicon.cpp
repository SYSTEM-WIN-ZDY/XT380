#include "lexicon.h"
#include "lexicon.generated.h"
#include <string.h>

static const size_t WORD_COUNT = sizeof(lex_words) / sizeof(lex_words[0]);
static const size_t PAIR_COUNT = sizeof(lex_pairs) / sizeof(lex_pairs[0]);
static const size_t ID_COUNT = sizeof(lex_representative) / sizeof(lex_representative[0]);

static int32_t frequency_score(uint32_t frequency)
{
    uint32_t base = 1;
    int32_t result = 0;
    while (base <= frequency / 2) { base *= 2; result += 64; }
    return result + (int32_t)(((uint64_t)frequency - base) * 64 / base);
}

const char *pinyin_word_text(uint32_t word) { return word < WORD_COUNT ? lex_texts + lex_words[word].text : ""; }
const char *pinyin_word_sounds(uint32_t word) { return word < WORD_COUNT ? lex_sounds + lex_words[word].sounds : ""; }
uint32_t pinyin_word_id(uint32_t word) { return word < WORD_COUNT ? lex_words[word].id : 0; }
int32_t pinyin_word_score(uint32_t word)
{
    return word < WORD_COUNT ? frequency_score(lex_words[word].frequency) - 26 * 64 : -100000;
}

static size_t lower_key(const char *key, size_t low, size_t high)
{
    while (low < high)
    {
        size_t middle = (low + high) / 2;
        if (strcmp(lex_keys + lex_words[middle].key, key) < 0) low = middle + 1;
        else high = middle;
    }
    return low;
}

static bool match_sounds(const char *input, const char *sounds, uint32_t *consumed, bool *incomplete)
{
    size_t position = 0;
    *incomplete = false;
    for (const char *p = sounds; *p; ++p)
    {
        if (*p == '\'')
        {
            if (input[position] == '\'') ++position;
            continue;
        }
        if (!input[position])
        {
            // Only the final syllable may be incomplete; do not invent more words.
            if (position && p > sounds && p[-1] != '\'' && !strchr(p, '\''))
            {
                *consumed = position;
                *incomplete = true;
                return true;
            }
            return false;
        }
        if (input[position] != *p) return false;
        ++position;
    }
    if (input[position] == '\'') ++position;
    *consumed = position;
    return true;
}

static int32_t match_priority(const PinyinMatch &value)
{
    return (int32_t)value.consumed * 2048 + pinyin_word_score(value.word) - (value.incomplete ? 128 : 0);
}

static void add_match(PinyinMatch *out, size_t *count, size_t capacity, const PinyinMatch &value)
{
    if (!capacity) return;
    for (size_t i = 0; i < *count; ++i)
        if (out[i].word == value.word && out[i].consumed == value.consumed) return;
    size_t position = *count;
    if (position == capacity)
    {
        position = 0;
        for (size_t i = 1; i < *count; ++i)
            if (match_priority(out[i]) < match_priority(out[position])) position = i;
        if (match_priority(value) <= match_priority(out[position])) return;
    }
    else ++*count;
    out[position] = value;
}

size_t pinyin_matches(const char *input, PinyinMatch *out, size_t capacity)
{
    char key[128] = {}, upper[128] = {};
    size_t length = 0, low = 0, high = WORD_COUNT, count = 0;
    bool complete_input = true;
    for (size_t i = 0; input[i]; ++i)
    {
        if (input[i] == '\'') continue;
        if (input[i] < 'a' || input[i] > 'z' || length + 2 >= sizeof(key))
        {
            complete_input = false;
            break;
        }
        key[length++] = input[i];
        key[length] = 0;
        memcpy(upper, key, length);
        upper[length] = '{';
        upper[length + 1] = 0;
        low = lower_key(key, low, high);
        high = lower_key(upper, low, high);
        if (low == high) { complete_input = false; break; }
        for (size_t word = low; word < high && !strcmp(lex_keys + lex_words[word].key, key); ++word)
        {
            PinyinMatch value = {(uint32_t)word, 0, false};
            if (match_sounds(input, pinyin_word_sounds(word), &value.consumed, &value.incomplete))
                add_match(out, &count, capacity, value);
        }
    }
    if (length && complete_input)
    {
        for (size_t word = low; word < high; ++word)
        {
            PinyinMatch value = {(uint32_t)word, 0, false};
            if (match_sounds(input, pinyin_word_sounds(word), &value.consumed, &value.incomplete) && value.incomplete)
                add_match(out, &count, capacity, value);
        }
    }
    return count;
}

uint32_t pinyin_text_id(const char *text)
{
    size_t low = 1, high = ID_COUNT;
    while (low < high)
    {
        size_t middle = (low + high) / 2;
        if (strcmp(lex_texts + lex_text_by_id[middle], text) < 0) low = middle + 1;
        else high = middle;
    }
    return low < ID_COUNT && !strcmp(lex_texts + lex_text_by_id[low], text) ? (uint32_t)low : 0;
}

static size_t first_pair(uint32_t previous)
{
    size_t low = 0, high = PAIR_COUNT;
    while (low < high)
    {
        size_t middle = (low + high) / 2;
        if (lex_pairs[middle].left < previous) low = middle + 1;
        else high = middle;
    }
    return low;
}

int32_t pinyin_transition(uint32_t previous, uint32_t next)
{
    if (!previous || !next) return 0;
    for (size_t i = first_pair(previous); i < PAIR_COUNT && lex_pairs[i].left == previous; ++i)
        if (lex_pairs[i].right == next) return frequency_score(lex_pairs[i].frequency) / 4;
    return 0;
}

size_t pinyin_predictions(uint32_t previous, uint32_t *out, size_t capacity)
{
    size_t count = 0;
    uint32_t frequencies[8] = {};
    if (capacity > 8) capacity = 8;
    for (size_t i = first_pair(previous); i < PAIR_COUNT && lex_pairs[i].left == previous; ++i)
    {
        size_t position = count;
        if (position == capacity) continue;
        while (position && frequencies[position - 1] < lex_pairs[i].frequency)
        {
            out[position] = out[position - 1];
            frequencies[position] = frequencies[position - 1];
            --position;
        }
        frequencies[position] = lex_pairs[i].frequency;
        out[position] = lex_representative[lex_pairs[i].right];
        ++count;
    }
    return count;
}
