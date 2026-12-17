#pragma once
#include "../xapi/include/xime.h"
#include "user_model.h"

struct PinyinEngineState;
struct PinyinEngine
{
    char composition[XIME_TEXT_BYTES];
    XImeU32 mode, page, consumed;
    bool consumed_keys[256];
    bool prediction_enabled, punctuation_enabled;
    PinyinUserModel model;
    PinyinEngineState *state;
    PinyinEngine();
    ~PinyinEngine();
    void process(const XImeEventV2 &event, XImeReplyV2 *reply, XImeUiV2 *ui, bool *mode_changed);
    // Source compatibility for the original engine harness; the wire V1 ABI is
    // implemented independently by the manager and is never reinterpreted.
    void process(const XImeEvent &event, XImeReply *reply, XImeUi *ui, bool *mode_changed);
    void accepted(XImeU64 sequence, bool success);
    void configure(XImeU32 options);
    void reset();
};
