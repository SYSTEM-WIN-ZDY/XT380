#pragma once
#if __STDC_HOSTED__
#include <stddef.h>
#endif
#include <stdint.h>

struct PinyinMatch
{
    uint32_t word, consumed;
    bool incomplete;
};
size_t pinyin_matches(const char *input, PinyinMatch *out, size_t capacity);
const char *pinyin_word_text(uint32_t word);
const char *pinyin_word_sounds(uint32_t word);
uint32_t pinyin_word_id(uint32_t word);
int32_t pinyin_word_score(uint32_t word);
int32_t pinyin_transition(uint32_t previous, uint32_t next);
size_t pinyin_predictions(uint32_t previous, uint32_t *out, size_t capacity);
uint32_t pinyin_text_id(const char *text);
