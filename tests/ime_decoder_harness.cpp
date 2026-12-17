#include "user/inmeth_pinyin/engine.h"
#include <ime_utf8.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

struct Harness
{
    PinyinEngine engine;
    XImeReplyV2 reply = {};
    XImeUiV2 ui = {};
    uint64_t sequence = 1;
    bool mode_changed = false;
    void event(uint64_t type, uint64_t value, unsigned kind = XIME_EVENT_KEY,
               bool accepted = true, uint64_t revision = 0, uint32_t modifiers = 0)
    {
        XImeEventV2 event = {};
        event.size = sizeof(event); event.version = 2;
        event.session = 77; event.context = 8; event.sequence = sequence++;
        event.message = type; event.value = value; event.kind = kind; event.mode = XIME_MODE_CHINESE;
        event.modifiers = modifiers;
        event.revision = kind == XIME_EVENT_KEY ? 0 : revision ? revision : ui.revision;
        engine.process(event, &reply, &ui, &mode_changed);
        engine.accepted(event.sequence, accepted);
        assert(ime_utf8_valid(reply.text, sizeof(reply.text)));
        assert(ime_utf8_valid(ui.preedit, sizeof(ui.preedit)));
        for (unsigned i = 0; i < ui.count; ++i) assert(ime_utf8_valid(ui.candidates[i], XIME_LABEL_BYTES));
    }
    void type(const char *text)
    {
        for (; *text; ++text) { event(10, *text); event(0, *text); event(9, *text); }
    }
    void choose(const char *text, bool accepted = true)
    {
        for (unsigned page = 0; page < 32; ++page)
        {
            for (unsigned i = 0; i < ui.count; ++i)
                if (!strcmp(ui.candidates[i], text)) { event(0, i, XIME_EVENT_CANDIDATE, accepted); return; }
            if (!(ui.flags & XIME_UI_NEXT)) break;
            event(0, 1, XIME_EVENT_PAGE);
        }
        fprintf(stderr, "Missing candidate: %s for %s\n", text, engine.composition);
        assert(false);
    }
};

int main()
{
    Harness h;
    h.type("jintiantianqihenhao");
    assert(!strcmp(h.ui.candidates[0], "今天天气很好"));
    h.event(0, ' '); assert(!strcmp(h.reply.text, "今天天气很好"));
    assert(!h.ui.visible && !(h.ui.flags & XIME_UI_PREDICTION));
    h.engine.reset(); h.type("woaizhongguo");
    assert(!strcmp(h.ui.candidates[0], "我爱中国"));
    h.engine.reset(); h.type("xi'an");
    assert(!strcmp(h.ui.candidates[0], "西安"));
    h.engine.reset(); h.type("xian");
    assert(!strcmp(h.ui.candidates[0], "先")); // A rare alternate reading must not borrow the whole character frequency.

    h.engine.reset(); h.type("shishi");
    char cold[256]; strcpy(cold, h.ui.candidates[0]);
    for (unsigned repeat = 0; repeat < 4; ++repeat)
    {
        h.choose("事实"); assert(!strcmp(h.reply.text, "事实"));
        h.engine.reset(); h.type("shishi");
    }
    assert(!strcmp(h.ui.candidates[0], "事实"));
    int learned = h.engine.model.score("shi'shi", "事实", "");
    assert(learned > 0);
    std::vector<unsigned char> snapshot(h.engine.model.bytes());
    assert(h.engine.model.save(snapshot.data(), snapshot.size()) == snapshot.size());
    Harness restored;
    assert(restored.engine.model.load(snapshot.data(), snapshot.size()));
    restored.type("shishi"); assert(!strcmp(restored.ui.candidates[0], "事实"));
    unsigned before = restored.engine.model.count();
    restored.choose("史诗", false); // A rejected/stale commit must not teach anything.
    assert(restored.engine.model.count() == before && !restored.engine.model.score("shi'shi", "史诗", ""));
    restored.engine.reset(); restored.engine.model.enabled = false; restored.type("shishi");
    assert(!strcmp(restored.ui.candidates[0], cold));
    restored.choose("事实"); assert(restored.engine.model.count() == before);
    restored.engine.model.enabled = true;
    for (unsigned i = 0; i < 8192; ++i) restored.engine.model.advance();
    assert(restored.engine.model.score("shi'shi", "事实", "") < learned);
    snapshot.back() ^= 1;
    assert(!restored.engine.model.load(snapshot.data(), snapshot.size()) && !restored.engine.model.count());

    Harness segments;
    segments.type("nihaozhongguo");
    segments.choose("你好");
    assert(segments.reply.action == XIME_REPLY_CONSUMED && !segments.reply.text[0]);
    assert(!strcmp(segments.engine.composition, "zhongguo"));
    assert(!segments.engine.model.count()); // Prefix confirmations are still in the composition.
    segments.choose("中国"); assert(!strcmp(segments.reply.text, "你好中国"));
    assert(segments.engine.model.score("ni'hao'zhong'guo", "你好中国", "") > 0);
    segments.engine.reset(); segments.type("nihaozhongguo"); segments.choose("你好");
    while (segments.engine.composition[0]) segments.event(7, '\b');
    segments.event(7, '\b'); assert(!strcmp(segments.engine.composition, "nihao"));
    segments.event(7, 128); assert(!segments.ui.visible);

    Harness pages;
    pages.type("shi");
    uint64_t old_revision = pages.ui.revision;
    pages.event(0, 3, XIME_EVENT_LAYOUT);
    assert(pages.ui.page_size == 3 && pages.ui.count == 3);
    pages.event(0, 1, XIME_EVENT_PAGE); assert(pages.ui.page == 1);
    pages.event(0, 0, XIME_EVENT_CANDIDATE, true, old_revision);
    assert(!pages.reply.text[0] && !strcmp(pages.engine.composition, "shi"));
    pages.event(0, 0, XIME_EVENT_PAGE); assert(pages.ui.page == 0 && !(pages.ui.flags & XIME_UI_PREVIOUS));
    for (unsigned i = 0; i < 100; ++i) pages.event(0, 1, XIME_EVENT_PAGE);
    assert(!(pages.ui.flags & XIME_UI_NEXT));

    Harness sentence;
    char spelling[128] = {};
    for (unsigned i = 0; i < 12; ++i) strcat(spelling, "zhongguo");
    sentence.type(spelling);
    assert(strlen(sentence.ui.candidates[0]) > XIME_CANDIDATE_BYTES);
    char expected[1024]; strcpy(expected, sentence.ui.preview);
    sentence.event(0, ' '); assert(!strcmp(sentence.reply.text, expected));

    Harness prediction;
    prediction.engine.configure(XIME_DATA_ENABLED | XIME_DATA_PUNCTUATION | XIME_DATA_PREDICTION);
    prediction.type("zhongguo"); prediction.event(0, ' ');
    assert(!strcmp(prediction.reply.text, "中国"));
    assert(prediction.ui.flags & XIME_UI_PREDICTION);
    char following[256]; strcpy(following, prediction.ui.candidates[0]);
    prediction.event(0, 0, XIME_EVENT_CANDIDATE);
    assert(!strcmp(prediction.reply.text, following));
    prediction.event(0, 'A'); assert(prediction.reply.action == XIME_REPLY_PASS && !prediction.ui.visible);
    prediction.engine.configure(XIME_DATA_ENABLED | XIME_DATA_PUNCTUATION);
    prediction.type("zhongguo"); prediction.event(0, ' ');
    assert(!prediction.ui.visible && !(prediction.ui.flags & XIME_UI_PREDICTION));

    Harness language;
    language.type("ni");
    language.event(9, XIME_KEY_SHIFT, XIME_EVENT_KEY, true, 0, XIME_MOD_SHIFT_TAP);
    assert(language.mode_changed && language.engine.mode == XIME_MODE_ENGLISH);
    assert(!strcmp(language.reply.text, "ni") && !language.ui.visible);
    for (char key : {'a', ',', '.', '?', '\'', '"', 'A'})
    {
        language.event(0, key);
        assert(language.reply.action == XIME_REPLY_PASS && !language.reply.text[0] && !language.ui.visible);
    }
    language.event(9, XIME_KEY_SHIFT);
    assert(!language.mode_changed && language.engine.mode == XIME_MODE_ENGLISH);
    language.event(9, XIME_KEY_SHIFT, XIME_EVENT_KEY, true, 0, XIME_MOD_SHIFT_TAP);
    assert(language.mode_changed && language.engine.mode == XIME_MODE_CHINESE);
    language.event(0, ' ', XIME_EVENT_KEY, true, 0, XIME_MOD_CTRL);
    assert(!language.mode_changed && language.reply.action == XIME_REPLY_PASS);

    Harness punctuation;
    punctuation.type("nihao"); punctuation.event(10, ','); punctuation.event(0, ',');
    assert(!strcmp(punctuation.reply.text, "你好，") && !punctuation.ui.visible);
    assert(punctuation.engine.model.score("ni'hao", "你好", "") > 0);
    punctuation.event(9, ','); assert(punctuation.reply.action == XIME_REPLY_CONSUMED);
    struct Symbol { char key; const char *text; };
    for (Symbol symbol : {Symbol{'.', "。"}, {'?', "？"}, {'!', "！"}, {';', "；"}, {':', "："},
                          {'(', "（"}, {')', "）"}, {'[', "【"}, {']', "】"}, {'<', "《"}, {'>', "》"},
                          {'\\', "、"}, {'~', "～"}, {'^', "……"}, {'_', "——"}, {'$', "￥"},
                          {'\'', "‘"}, {'\'', "’"}, {'"', "“"}, {'"', "”"}})
    {
        punctuation.event(10, symbol.key);
        assert(punctuation.reply.action == XIME_REPLY_CONSUMED);
        punctuation.event(0, symbol.key);
        assert(!strcmp(punctuation.reply.text, symbol.text) && !punctuation.ui.visible);
        punctuation.event(9, symbol.key);
        assert(punctuation.reply.action == XIME_REPLY_CONSUMED);
    }
    punctuation.type("xi'an"); punctuation.event(0, '.'); assert(!strcmp(punctuation.reply.text, "西安。"));
    punctuation.type("nihaozhongguo"); punctuation.choose("你好");
    punctuation.event(0, '!'); assert(!strcmp(punctuation.reply.text, "你好中国！"));
    punctuation.event(0, ',', XIME_EVENT_KEY, true, 0, XIME_MOD_CAPS);
    assert(punctuation.reply.action == XIME_REPLY_PASS);
    punctuation.event(0, '.', XIME_EVENT_KEY, true, 0, XIME_MOD_CTRL);
    assert(punctuation.reply.action == XIME_REPLY_PASS);
    // Punctuation after a commit must dismiss predictions without choosing one.
    punctuation.engine.configure(XIME_DATA_ENABLED | XIME_DATA_PUNCTUATION | XIME_DATA_PREDICTION);
    punctuation.type("zhongguo"); punctuation.event(0, ' ');
    assert(punctuation.ui.flags & XIME_UI_PREDICTION);
    punctuation.event(0, ','); assert(!strcmp(punctuation.reply.text, "，") && !punctuation.ui.visible);
    punctuation.engine.configure(XIME_DATA_ENABLED);
    punctuation.type("nihao"); punctuation.event(0, ',');
    assert(!strcmp(punctuation.reply.text, "你好,") && !punctuation.ui.visible);
    puts("Sentence decoding, ambiguity, frequency, learning, recovery, segmentation, paging and prediction tests passed");
}
