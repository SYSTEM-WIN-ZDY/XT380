#include "engine.h"
#include "lexicon.h"
#include <ime_utf8.h>
#include <stdlib.h>
#include <string.h>

static const unsigned BEAM = 16, CANDIDATES = 256, MAX_WORDS = 64, KEY_BYTES = 384;
static const uint32_t USER_WORD = 0x80000000U, NO_WORD = 0xffffffffU;
static const int32_t NEGATIVE = -1000000000;
struct Candidate
{
    char text[XIME_COMMIT_BYTES], key[KEY_BYTES];
    uint32_t words[MAX_WORDS], word_count, consumed;
    int32_t score;
};
struct Path
{
    int32_t score;
    uint32_t word;
    uint16_t previous_position, previous_slot, bytes, syllables;
};
struct Locked
{
    Candidate candidate;
    char raw[XIME_TEXT_BYTES];
};
struct PinyinEngineState
{
    Candidate candidates[CANDIDATES];
    unsigned count, page_size, selected;
    bool dirty, predicting, single_quote, double_quote;
    Path paths[XIME_TEXT_BYTES][BEAM];
    unsigned counts[XIME_TEXT_BYTES];
    Locked locked[MAX_WORDS];
    unsigned locked_count;
    char locked_text[XIME_COMMIT_BYTES], locked_key[KEY_BYTES];
    char previous[64];
    uint32_t previous_id;
    uint64_t revision, signature, pending_sequence;
    PinyinLearningEntry pending[MAX_WORDS + 1];
    unsigned pending_count;
};

static bool append(char *to, size_t capacity, const char *text)
{
    size_t used = strlen(to), count = strlen(text);
    if (count >= capacity - used) return false;
    memcpy(to + used, text, count + 1);
    return true;
}

static void copy_label(char *to, size_t capacity, const char *text)
{
    size_t used = 0;
    while (text[used])
    {
        size_t n = ime_utf8_scalar_bytes(text + used, 4);
        if (!n || used + n >= capacity) break;
        memcpy(to + used, text + used, n);
        used += n;
    }
    to[used] = 0;
}

static const char *word_text(const PinyinEngine &engine, uint32_t word)
{
    if (word == NO_WORD) return "";
    if (!(word & USER_WORD)) return pinyin_word_text(word);
    const PinyinLearningEntry *entry = engine.model.entry(word & ~USER_WORD);
    return entry ? entry->text : "";
}

static const char *word_key(const PinyinEngine &engine, uint32_t word)
{
    if (word == NO_WORD) return "";
    if (!(word & USER_WORD)) return pinyin_word_sounds(word);
    const PinyinLearningEntry *entry = engine.model.entry(word & ~USER_WORD);
    return entry ? entry->key : "";
}

static uint32_t word_id(const PinyinEngine &engine, uint32_t word)
{
    return word == NO_WORD ? 0 : word & USER_WORD ? pinyin_text_id(word_text(engine, word)) : pinyin_word_id(word);
}

static unsigned syllables(const char *key)
{
    unsigned result = *key ? 1 : 0;
    for (; *key; ++key) if (*key == '\'') ++result;
    return result;
}

static bool user_match(const char *raw, const char *key, uint32_t *consumed)
{
    unsigned position = 0;
    for (; *key; ++key)
    {
        if (*key == '\'') { if (raw[position] == '\'') ++position; continue; }
        if (raw[position] != *key) return false;
        ++position;
    }
    if (raw[position] == '\'') ++position;
    *consumed = position;
    return position != 0;
}

PinyinEngine::PinyinEngine()
    : composition{}, mode(XIME_MODE_CHINESE), page(0), consumed(0), consumed_keys{},
      prediction_enabled(false), punctuation_enabled(true),
      model(), state((PinyinEngineState *)calloc(1, sizeof(PinyinEngineState)))
{
    if (state) { state->page_size = XIME_MAX_CANDIDATES; state->dirty = true; state->revision = 1; }
}

PinyinEngine::~PinyinEngine() { free(state); }

void PinyinEngine::configure(XImeU32 options)
{
    bool prediction = (options & XIME_DATA_PREDICTION) != 0;
    bool punctuation = (options & XIME_DATA_PUNCTUATION) != 0;
    if (prediction_enabled != prediction || punctuation_enabled != punctuation) reset();
    prediction_enabled = prediction;
    punctuation_enabled = punctuation;
    model.enabled = (options & XIME_DATA_ENABLED) != 0;
}

void PinyinEngine::reset()
{
    composition[0] = 0;
    page = consumed = 0;
    memset(consumed_keys, 0, sizeof(consumed_keys));
    if (!state) return;
    state->count = state->locked_count = state->pending_count = state->previous_id = state->selected = 0;
    state->previous[0] = state->locked_text[0] = state->locked_key[0] = 0;
    state->predicting = false;
    state->single_quote = state->double_quote = false;
    state->dirty = true;
    state->pending_sequence = 0;
}

static void add_candidate(PinyinEngineState *state, const Candidate &value)
{
    if (!value.text[0]) return;
    for (unsigned i = 0; i < state->count; ++i)
    {
        if (state->candidates[i].consumed == value.consumed && !strcmp(state->candidates[i].text, value.text))
        {
            if (value.score > state->candidates[i].score) state->candidates[i] = value;
            return;
        }
    }
    if (state->count < CANDIDATES) state->candidates[state->count++] = value;
    else
    {
        unsigned worst = 0;
        for (unsigned i = 1; i < state->count; ++i)
            if (state->candidates[i].score < state->candidates[worst].score) worst = i;
        if (value.score > state->candidates[worst].score) state->candidates[worst] = value;
    }
}

static void sort_candidates(PinyinEngineState *state)
{
    for (unsigned i = 1; i < state->count; ++i)
    {
        Candidate value = state->candidates[i];
        unsigned j = i;
        while (j && (value.score > state->candidates[j - 1].score ||
                     (value.score == state->candidates[j - 1].score &&
                      strcmp(value.text, state->candidates[j - 1].text) < 0)))
        {
            state->candidates[j] = state->candidates[j - 1];
            --j;
        }
        state->candidates[j] = value;
    }
}

static void insert_path(PinyinEngineState *state, unsigned end, const Path &path)
{
    unsigned count = state->counts[end];
    unsigned at = 0;
    while (at < count && state->paths[end][at].score >= path.score) ++at;
    if (at >= BEAM) return;
    if (count < BEAM) ++count;
    for (unsigned i = count - 1; i > at; --i) state->paths[end][i] = state->paths[end][i - 1];
    state->paths[end][at] = path;
    state->counts[end] = count;
}

static bool reconstruct(const PinyinEngine &engine, unsigned end, unsigned slot, Candidate *candidate)
{
    PinyinEngineState *state = engine.state;
    uint32_t words[MAX_WORDS];
    unsigned count = 0, position = end;
    while (position)
    {
        const Path &path = state->paths[position][slot];
        if (count == MAX_WORDS || path.previous_position >= position) return false;
        words[count++] = path.word;
        position = path.previous_position;
        slot = path.previous_slot;
    }
    memset(candidate, 0, sizeof(*candidate));
    for (unsigned i = count; i; --i)
    {
        uint32_t word = words[i - 1];
        if (candidate->key[0] && !append(candidate->key, sizeof(candidate->key), "'")) return false;
        if (!append(candidate->key, sizeof(candidate->key), word_key(engine, word)) ||
            !append(candidate->text, sizeof(candidate->text), word_text(engine, word))) return false;
        candidate->words[candidate->word_count++] = word;
    }
    candidate->consumed = end;
    return true;
}

static void predictions(PinyinEngine &engine)
{
    PinyinEngineState *state = engine.state;
    if (!engine.prediction_enabled || !state->previous[0]) return;
    uint32_t words[8];
    size_t count = pinyin_predictions(state->previous_id, words, 8);
    for (size_t i = 0; i < count; ++i)
    {
        Candidate value = {};
        copy_label(value.text, sizeof(value.text), word_text(engine, words[i]));
        copy_label(value.key, sizeof(value.key), word_key(engine, words[i]));
        value.words[0] = words[i]; value.word_count = 1;
        value.score = pinyin_transition(state->previous_id, pinyin_word_id(words[i])) +
                      engine.model.score(value.key, value.text, state->previous);
        add_candidate(state, value);
    }
    for (unsigned i = 0; i < engine.model.count(); ++i)
    {
        const PinyinLearningEntry *entry = engine.model.entry(i);
        if (!entry || !entry->previous[0] || strcmp(entry->previous, state->previous)) continue;
        Candidate value = {};
        strcpy(value.text, entry->text); strcpy(value.key, entry->key);
        value.words[0] = USER_WORD | i; value.word_count = 1;
        value.score = 192 + engine.model.score(value.key, value.text, state->previous);
        add_candidate(state, value);
    }
    state->predicting = state->count != 0;
}

static void decode(PinyinEngine &engine)
{
    PinyinEngineState *state = engine.state;
    if (!state || !state->dirty) return;
    state->dirty = false;
    state->count = 0;
    state->predicting = false;
    unsigned length = strlen(engine.composition);
    if (!length) { predictions(engine); sort_candidates(state); return; }
    memset(state->counts, 0, sizeof(state->counts));
    state->counts[0] = 1;
    state->paths[0][0] = {0, NO_WORD, 0, 0, 0, 0};
    unsigned locked_syllables = syllables(state->locked_key);
    for (unsigned start = 0; start < length; ++start)
    {
        if (!state->counts[start]) continue;
        PinyinMatch matches[96];
        size_t match_count = pinyin_matches(engine.composition + start, matches, 64);
        // Learned phrases supplement the immutable lexicon, including new words.
        for (unsigned i = 0; i < engine.model.count() && match_count < 96; ++i)
        {
            const PinyinLearningEntry *entry = engine.model.entry(i);
            uint32_t consumed = 0;
            if (entry && !entry->previous[0] && user_match(engine.composition + start, entry->key, &consumed))
                matches[match_count++] = {USER_WORD | i, consumed, false};
        }
        for (unsigned slot = 0; slot < state->counts[start]; ++slot)
        {
            const Path current = state->paths[start][slot];
            const char *previous = start ? word_text(engine, current.word) : state->previous;
            uint32_t previous_id = start ? word_id(engine, current.word) : state->previous_id;
            for (size_t i = 0; i < match_count; ++i)
            {
                const PinyinMatch &match = matches[i];
                unsigned end = start + match.consumed;
                if (end > length || end <= start) continue;
                const char *text = word_text(engine, match.word), *key = word_key(engine, match.word);
                unsigned bytes = current.bytes + strlen(text), sounds = current.syllables + syllables(key);
                if (bytes + strlen(state->locked_text) >= XIME_COMMIT_BYTES || sounds + locked_syllables > MAX_WORDS)
                    continue;
                int32_t base = match.word & USER_WORD ? -1280 : pinyin_word_score(match.word);
                int32_t score = current.score + base - (match.incomplete ? 512 : 0) +
                                pinyin_transition(previous_id, word_id(engine, match.word)) +
                                engine.model.score(key, text, previous);
                Path path = {score, match.word, (uint16_t)start, (uint16_t)slot,
                             (uint16_t)bytes, (uint16_t)sounds};
                insert_path(state, end, path);
            }
        }
    }
    for (unsigned slot = 0; slot < state->counts[length]; ++slot)
    {
        Candidate value;
        if (reconstruct(engine, length, slot, &value))
        {
            value.score = 1000000 + state->paths[length][slot].score +
                          engine.model.score(value.key, value.text, state->previous);
            add_candidate(state, value);
        }
    }
    // Prefix choices remain accessible so the user can correct a sentence's
    // segmentation. Each candidate owns its exact source consumption range.
    PinyinMatch matches[CANDIDATES];
    size_t count = pinyin_matches(engine.composition, matches, CANDIDATES);
    for (size_t i = 0; i < count; ++i)
    {
        Candidate value = {};
        strcpy(value.text, pinyin_word_text(matches[i].word));
        strcpy(value.key, pinyin_word_sounds(matches[i].word));
        value.words[0] = matches[i].word; value.word_count = 1; value.consumed = matches[i].consumed;
        value.score = (value.consumed == length ? 1000000 : (int32_t)value.consumed * 2048) +
                      pinyin_word_score(matches[i].word) - (matches[i].incomplete ? 512 : 0) +
                      engine.model.score(value.key, value.text, state->previous);
        add_candidate(state, value);
    }
    for (unsigned i = 0; i < engine.model.count(); ++i)
    {
        const PinyinLearningEntry *entry = engine.model.entry(i);
        uint32_t used = 0;
        if (!entry || entry->previous[0] || !user_match(engine.composition, entry->key, &used)) continue;
        Candidate value = {};
        strcpy(value.text, entry->text); strcpy(value.key, entry->key);
        value.words[0] = USER_WORD | i; value.word_count = 1; value.consumed = used;
        value.score = (used == length ? 1000000 : (int32_t)used * 2048) - 1280 +
                      engine.model.score(value.key, value.text, state->previous);
        add_candidate(state, value);
    }
    sort_candidates(state);
    unsigned max_page = state->count ? (state->count - 1) / state->page_size : 0;
    if (engine.page > max_page) engine.page = max_page;
}

static void publish(PinyinEngine &engine, const XImeEventV2 &event, XImeUiV2 *ui)
{
    PinyinEngineState *state = engine.state;
    memset(ui, 0, sizeof(*ui));
    ui->size = sizeof(*ui); ui->version = XIME_ABI_V2;
    ui->session = event.session; ui->context = event.context; ui->sequence = event.sequence;
    if (!state) return;
    decode(engine);
    ui->page_size = state->page_size;
    ui->page = engine.page;
    unsigned first = engine.page * state->page_size;
    ui->count = state->count > first ? state->count - first : 0;
    if (ui->count > state->page_size) ui->count = state->page_size;
    if (state->selected >= ui->count) state->selected = 0;
    ui->selected = state->selected;
    ui->visible = engine.composition[0] || state->locked_count || state->predicting;
    if (engine.page) ui->flags |= XIME_UI_PREVIOUS;
    if (first + ui->count < state->count) ui->flags |= XIME_UI_NEXT;
    if (state->predicting) ui->flags |= XIME_UI_PREDICTION;
    append(ui->preedit, sizeof(ui->preedit), state->locked_text);
    append(ui->preedit, sizeof(ui->preedit), engine.composition);
    for (unsigned i = 0; i < ui->count; ++i)
        copy_label(ui->candidates[i], XIME_LABEL_BYTES, state->candidates[first + i].text);
    if (ui->count)
    {
        append(ui->preview, sizeof(ui->preview), state->locked_text);
        append(ui->preview, sizeof(ui->preview), state->candidates[first + ui->selected].text);
        engine.consumed = state->candidates[first].consumed;
    }
    // Do not invalidate a held pointer just because a KEYUP echoed the same UI.
    uint64_t signature = 1469598103934665603ULL;
    const unsigned char *bytes = (const unsigned char *)&ui->visible;
    for (size_t i = 0; i < sizeof(*ui) - 32; ++i)
    {
        // revision itself is zero until the content hash has been computed.
        signature = (signature ^ bytes[i]) * 1099511628211ULL;
    }
    if (signature != state->signature) { ++state->revision; state->signature = signature; }
    ui->revision = state->revision;
}

static void pending_word(PinyinEngine &engine, uint32_t word, const char *previous)
{
    PinyinEngineState *state = engine.state;
    if (state->pending_count >= MAX_WORDS + 1) return;
    const char *key = word_key(engine, word), *text = word_text(engine, word);
    if (strlen(key) >= sizeof(state->pending[0].key) || strlen(text) >= sizeof(state->pending[0].text)) return;
    PinyinLearningEntry &entry = state->pending[state->pending_count++];
    memset(&entry, 0, sizeof(entry));
    strcpy(entry.key, key); strcpy(entry.text, text);
    copy_label(entry.previous, sizeof(entry.previous), previous);
}

static void stage_learning(PinyinEngine &engine, const Candidate &chosen, uint64_t sequence)
{
    PinyinEngineState *state = engine.state;
    state->pending_count = 0;
    state->pending_sequence = sequence;
    char previous[64]; strcpy(previous, state->previous);
    for (unsigned segment = 0; segment <= state->locked_count; ++segment)
    {
        const Candidate &candidate = segment < state->locked_count ? state->locked[segment].candidate : chosen;
        for (unsigned i = 0; i < candidate.word_count; ++i)
        {
            pending_word(engine, candidate.words[i], previous);
            copy_label(previous, sizeof(previous), word_text(engine, candidate.words[i]));
        }
    }
    PinyinLearningEntry sentence = {};
    bool valid = append(sentence.key, sizeof(sentence.key), state->locked_key);
    if (sentence.key[0]) valid = valid && append(sentence.key, sizeof(sentence.key), "'");
    valid = valid && append(sentence.key, sizeof(sentence.key), chosen.key) &&
            append(sentence.text, sizeof(sentence.text), state->locked_text) &&
            append(sentence.text, sizeof(sentence.text), chosen.text);
    if (valid && state->pending_count < MAX_WORDS + 1)
    {
        copy_label(sentence.previous, sizeof(sentence.previous), state->previous);
        state->pending[state->pending_count++] = sentence;
    }
    strcpy(state->previous, previous);
    state->previous_id = pinyin_text_id(previous);
}

void PinyinEngine::accepted(XImeU64 sequence, bool success)
{
    if (!state || state->pending_sequence != sequence) return;
    if (success && state->pending_count)
    {
        model.advance();
        for (unsigned i = 0; i < state->pending_count; ++i)
        {
            const PinyinLearningEntry &entry = state->pending[i];
            bool duplicate = false;
            for (unsigned j = 0; j < i; ++j)
                if (!strcmp(entry.key, state->pending[j].key) && !strcmp(entry.text, state->pending[j].text) &&
                    !strcmp(entry.previous, state->pending[j].previous)) duplicate = true;
            if (duplicate) continue;
            model.learn(entry.key, entry.text, "");
            if (entry.previous[0]) model.learn(entry.key, entry.text, entry.previous);
        }
    }
    state->pending_sequence = 0;
    state->pending_count = 0;
    state->dirty = true;
    if (!success) reset();
}

static void choose(PinyinEngine &engine, unsigned index, const XImeEventV2 &event, XImeReplyV2 *reply)
{
    PinyinEngineState *state = engine.state;
    unsigned at = engine.page * state->page_size + index;
    if (index >= state->page_size || at >= state->count) return;
    const Candidate chosen = state->candidates[at];
    if (!state->predicting && chosen.consumed < strlen(engine.composition))
    {
        if (state->locked_count == MAX_WORDS ||
            strlen(state->locked_text) + strlen(chosen.text) >= sizeof(state->locked_text) ||
            strlen(state->locked_key) + strlen(chosen.key) + 1 >= sizeof(state->locked_key)) return;
        Locked &locked = state->locked[state->locked_count++];
        locked.candidate = chosen;
        memcpy(locked.raw, engine.composition, chosen.consumed);
        locked.raw[chosen.consumed] = 0;
        append(state->locked_text, sizeof(state->locked_text), chosen.text);
        if (state->locked_key[0]) append(state->locked_key, sizeof(state->locked_key), "'");
        append(state->locked_key, sizeof(state->locked_key), chosen.key);
        memmove(engine.composition, engine.composition + chosen.consumed,
                strlen(engine.composition + chosen.consumed) + 1);
    }
    else
    {
        if (!append(reply->text, sizeof(reply->text), state->locked_text) ||
            !append(reply->text, sizeof(reply->text), chosen.text)) { reply->text[0] = 0; return; }
        stage_learning(engine, chosen, event.sequence);
        reply->action = XIME_REPLY_COMMIT_UTF8;
        engine.composition[0] = 0;
        state->locked_count = 0;
        state->locked_text[0] = state->locked_key[0] = 0;
    }
    engine.page = state->selected = 0;
    state->dirty = true;
}

static void literal(PinyinEngine &engine, XImeReplyV2 *reply, uint64_t value, bool include_value)
{
    append(reply->text, sizeof(reply->text), engine.state->locked_text);
    append(reply->text, sizeof(reply->text), engine.composition);
    if (include_value)
    {
        char bytes[5] = {};
        memcpy(bytes, &value, 4);
        append(reply->text, sizeof(reply->text), bytes);
    }
    if (reply->text[0]) reply->action = XIME_REPLY_COMMIT_UTF8;
    engine.reset();
}

static const char *chinese_punctuation(uint64_t key, const PinyinEngineState *state)
{
    switch (key)
    {
    case ',': return "，";
    case '.': return "。";
    case '?': return "？";
    case '!': return "！";
    case ';': return "；";
    case ':': return "：";
    case '(': return "（";
    case ')': return "）";
    case '[': return "【";
    case ']': return "】";
    case '<': return "《";
    case '>': return "》";
    case '\\': return "、";
    case '~': return "～";
    case '^': return "……";
    case '_': return "——";
    case '$': return "￥";
    case '\'': return state->single_quote ? "’" : "‘";
    case '"': return state->double_quote ? "”" : "“";
    default: return NULL;
    }
}

static void punctuate(PinyinEngine &engine, const XImeEventV2 &event, XImeReplyV2 *reply, const char *symbol)
{
    PinyinEngineState *state = engine.state;
    bool composing = engine.composition[0] || state->locked_count;
    // A punctuation key confirms a complete conversion, never an unsolicited
    // next-word prediction or just the first prefix of the pending spelling.
    unsigned index = state->count;
    if (composing && engine.composition[0])
    {
        unsigned first = engine.page * state->page_size + state->selected;
        if (first < state->count && state->candidates[first].consumed == strlen(engine.composition)) index = first;
        else for (unsigned i = 0; i < state->count; ++i)
            if (state->candidates[i].consumed == strlen(engine.composition)) { index = i; break; }
    }
    const char *text = !composing ? "" : index < state->count ? state->candidates[index].text : engine.composition;
    if (strlen(state->locked_text) + strlen(text) + strlen(symbol) >= sizeof(reply->text))
    {
        // Retain the editable composition if the combined wire record cannot fit.
        reply->action = XIME_REPLY_CONSUMED;
        return;
    }
    if (composing && index < state->count)
    {
        engine.page = index / state->page_size;
        choose(engine, index % state->page_size, event, reply);
    }
    else if (composing)
    {
        append(reply->text, sizeof(reply->text), state->locked_text);
        append(reply->text, sizeof(reply->text), engine.composition);
        engine.composition[0] = 0;
        state->locked_count = 0;
        state->locked_text[0] = state->locked_key[0] = 0;
    }
    append(reply->text, sizeof(reply->text), symbol);
    reply->action = XIME_REPLY_COMMIT_UTF8;
    if (event.value == '\'') state->single_quote = !state->single_quote;
    if (event.value == '"') state->double_quote = !state->double_quote;
    state->previous[0] = 0;
    state->previous_id = 0;
    state->predicting = false;
    state->dirty = true;
    engine.page = state->selected = 0;
}

void PinyinEngine::process(const XImeEventV2 &event, XImeReplyV2 *reply, XImeUiV2 *ui, bool *mode_changed)
{
    memset(reply, 0, sizeof(*reply));
    reply->size = sizeof(*reply); reply->version = XIME_ABI_V2;
    reply->session = event.session; reply->sequence = event.sequence; reply->context = event.context;
    reply->action = XIME_REPLY_PASS;
    *mode_changed = false;
    if (!state) { memset(ui, 0, sizeof(*ui)); return; }
    if (event.kind == XIME_EVENT_RESET)
    {
        reset(); mode = event.mode;
        publish(*this, event, ui);
        return;
    }
    decode(*this);
    uint64_t key = event.value;
    bool composing = composition[0] || state->locked_count;
    bool toggle = event.message == 9 && key == XIME_KEY_SHIFT && (event.modifiers & XIME_MOD_SHIFT_TAP);
    const char *punctuation = chinese_punctuation(key, state);
    char ascii_punctuation[2] = {(char)key, 0};
    if (punctuation && !punctuation_enabled) punctuation = ascii_punctuation;
    if (event.kind == XIME_EVENT_PAGE || event.kind == XIME_EVENT_LAYOUT || event.kind == XIME_EVENT_CANDIDATE)
    {
        reply->action = XIME_REPLY_CONSUMED;
        if (!event.revision || event.revision == state->revision)
        {
            if (event.kind == XIME_EVENT_CANDIDATE) choose(*this, (unsigned)key, event, reply);
            else if (event.kind == XIME_EVENT_PAGE)
            {
                if (key == 0 && page) --page;
                if (key == 1 && (page + 1) * state->page_size < state->count) ++page;
                state->selected = 0;
            }
            else if (key >= 1 && key <= XIME_MAX_CANDIDATES)
            {
                unsigned first = page * state->page_size;
                state->page_size = (unsigned)key;
                page = first / state->page_size;
                state->selected = 0;
            }
        }
    }
    else if (toggle)
    {
        if (composing) literal(*this, reply, 0, false);
        else reset();
        mode = mode == XIME_MODE_CHINESE ? XIME_MODE_ENGLISH : XIME_MODE_CHINESE;
        *mode_changed = true;
    }
    else if (event.message == 9 && key < 256 && consumed_keys[key])
    {
        consumed_keys[key] = false;
        reply->action = XIME_REPLY_CONSUMED;
    }
    else if (mode == XIME_MODE_ENGLISH || (event.modifiers & XIME_MOD_CAPS) || (key >= 'A' && key <= 'Z'))
    {
        if (event.message == 0 && composing) literal(*this, reply, key, true);
        else if (!composing) { state->previous[0] = 0; state->dirty = true; }
    }
    else if (event.modifiers & (XIME_MOD_CTRL | XIME_MOD_ALT | XIME_MOD_WIN))
    {
        reset();
    }
    else if (event.message == 10 || event.message == 9 || event.message == 16)
    {
        if (composing || (key >= 'a' && key <= 'z') ||
            (punctuation && !(key == '\'' && composition[0])) ||
            (state->predicting && (key == ' ' || (key >= '1' && key <= '9'))))
            reply->action = XIME_REPLY_CONSUMED;
    }
    else if (event.message == 0 || event.message == 7)
    {
        if (punctuation && !(key == '\'' && composition[0]))
            punctuate(*this, event, reply, punctuation);
        else if (key >= 'a' && key <= 'z')
        {
            size_t length = strlen(composition);
            if (length + 1 < sizeof(composition)) { composition[length] = (char)key; composition[length + 1] = 0; }
            page = state->selected = 0;
            state->dirty = true;
            reply->action = XIME_REPLY_CONSUMED;
        }
        else if (composing || state->predicting)
        {
            reply->action = XIME_REPLY_CONSUMED;
            if (key == '\b' || key == 129)
            {
                if (composition[0]) composition[strlen(composition) - 1] = 0;
                else if (state->locked_count)
                {
                    Locked &locked = state->locked[--state->locked_count];
                    strcpy(composition, locked.raw);
                    state->locked_text[strlen(state->locked_text) - strlen(locked.candidate.text)] = 0;
                    size_t n = strlen(state->locked_key) - strlen(locked.candidate.key);
                    if (n && state->locked_key[n - 1] == '\'') --n;
                    state->locked_key[n] = 0;
                }
                else { state->previous[0] = 0; reply->action = XIME_REPLY_PASS; }
                page = state->selected = 0; state->dirty = true;
            }
            else if (key == 128 || key == 27) reset();
            else if (key == '=' || key == 158)
            {
                if ((page + 1) * state->page_size < state->count) ++page;
                state->selected = 0;
            }
            else if (key == '-' || key == 153) { if (page) --page; state->selected = 0; }
            else if (key == '\'' && composition[0])
            {
                size_t n = strlen(composition);
                if (composition[n - 1] != '\'' && n + 1 < sizeof(composition))
                { composition[n] = '\''; composition[n + 1] = 0; state->dirty = true; }
                page = state->selected = 0;
            }
            else if (key == ' ' || (key >= '1' && key <= '9'))
                choose(*this, key == ' ' ? state->selected : (unsigned)(key - '1'), event, reply);
            else if (key == '\n' || key == 131)
            {
                if (composing) literal(*this, reply, 0, false);
                else { reset(); reply->action = XIME_REPLY_PASS; }
            }
            else if (key >= ' ' && key < 128)
            {
                if (composing) literal(*this, reply, key, true);
                else { reset(); reply->action = XIME_REPLY_PASS; }
            }
            else { reset(); reply->action = XIME_REPLY_PASS; }
        }
        else if (key < ' ' || key >= 128)
        {
            // Navigation/deletion makes the old document context unreliable.
            state->previous[0] = 0; state->previous_id = 0; state->dirty = true;
        }
    }
    if (event.message == 10 && key < 256) consumed_keys[key] = reply->action != XIME_REPLY_PASS;
    publish(*this, event, ui);
}

void PinyinEngine::process(const XImeEvent &event, XImeReply *reply, XImeUi *ui, bool *mode_changed)
{
    XImeEventV2 modern = {};
    memcpy(&modern, &event, sizeof(event));
    XImeReplyV2 result;
    XImeUiV2 display;
    process(modern, &result, &display, mode_changed);
    memset(reply, 0, sizeof(*reply));
    memcpy(reply, &result, 40);
    reply->size = sizeof(*reply); reply->version = XIME_ABI_VERSION;
    copy_label(reply->text, sizeof(reply->text), result.text);
    memset(ui, 0, sizeof(*ui));
    memcpy(ui, &display, 48);
    ui->size = sizeof(*ui); ui->version = XIME_ABI_VERSION;
    copy_label(ui->preedit, sizeof(ui->preedit), display.preedit);
    for (unsigned i = 0; i < display.count; ++i) copy_label(ui->candidates[i], XIME_CANDIDATE_BYTES, display.candidates[i]);
    if (!composition[0] && state && !state->locked_count) ui->visible = false;
}
