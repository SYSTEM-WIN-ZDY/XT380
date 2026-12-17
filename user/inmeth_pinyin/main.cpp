#include "engine.h"
#include <errno.h>
#include <x3api.h>
#include <xlaunch.h>
#include <xj380_i18n.h>

static XImeUserData data_request(uint32_t operation, uint64_t session)
{
    XImeUserData request = {};
    request.size = sizeof(request);
    request.version = XIME_ABI_V2;
    request.operation = operation;
    request.session = session;
    return request;
}

static bool load_model(PinyinEngine &engine, uint64_t session, void *buffer, uint64_t *generation)
{
    XImeUserData request = data_request(XIME_DATA_LOAD, session);
    request.buffer = (uint64_t)buffer;
    request.capacity = XIME_USER_DATA_LIMIT;
    int64_t result = xapi_ImeUserData(&request);
    engine.model.clear();
    engine.model.enabled = false;
    if (result < 0) return false;
    *generation = request.generation;
    engine.model.load(buffer, request.length);
    engine.configure(request.flags);
    return true;
}

static bool save_model(PinyinEngine &engine, uint64_t session, uint64_t generation, void *buffer)
{
    if (!engine.model.enabled || !engine.model.dirty) return false;
    size_t length = engine.model.save(buffer, XIME_USER_DATA_LIMIT);
    if (!length) return false;
    XImeUserData request = data_request(XIME_DATA_SAVE, session);
    request.buffer = (uint64_t)buffer;
    request.capacity = request.length = length;
    request.generation = generation;
    request.flags = XIME_DATA_ASYNC;
    if (xapi_ImeUserData(&request) < 0) return false;
    engine.model.dirty = false;
    return true;
}

int main(int argc, char **argv)
{
    XImeRegistration registration = {};
    registration.size = sizeof(registration);
    registration.version = XIME_ABI_VERSION;
    strcpy(registration.id, "xingji.pinyin");
    strncpy(registration.name, xapi_Translate(xj380_read_language(), "pinyin_ui.name", NULL), sizeof(registration.name) - 1);
    if (xapi_ImeRegister(&registration) < 0) return 1;
    if (argc > 1 && !strcmp(argv[1], "--register")) return 0;
    XImeSessionV2 session = {};
    session.size = sizeof(session);
    session.version = XIME_ABI_V2;
    session.capabilities = XIME_CAP_PAGING | XIME_CAP_LONG_TEXT;
    if (xapi_ImeAttachV2(&session) < 0)
    {
        char *arguments[] = {(char *)"/apps/xingji-pinyin/settings.elf", NULL};
        return (INT64)xj380_launch_desktop_entry(arguments[0], arguments) > 0 ? 0 : 1;
    }
    PinyinEngine engine;
    void *buffer = malloc(XIME_USER_DATA_LIMIT);
    uint64_t generation = 0;
    engine.model.enabled = false;
    bool storage_ready = false, saving = false;
    unsigned idle_ticks = 0, events = 0;
    while (true)
    {
        XImeEventV2 event = {};
        event.size = sizeof(event);
        event.version = XIME_ABI_V2;
        int64_t result = xapi_ImeGetEventV2(&event);
        if (result == -EAGAIN)
        {
            xapi_Sleep(5);
            ++idle_ticks;
        }
        else if (result < 0) break;
        else
        {
            XImeReplyV2 reply;
            XImeUiV2 ui;
            bool mode_changed;
            uint32_t old_mode = engine.mode;
            engine.process(event, &reply, &ui, &mode_changed);
            if (event.kind == XIME_EVENT_RESET)
            {
                // Manager clears/preferences also reset the session context.
                XImeUserData info = data_request(XIME_DATA_INFO, session.session);
                bool unchanged = storage_ready && xapi_ImeUserData(&info) == 0 && info.generation == generation;
                if (unchanged) engine.configure(info.flags);
                else
                {
                    storage_ready = buffer && load_model(engine, session.session, buffer, &generation);
                    saving = false;
                }
                continue;
            }
            if (mode_changed)
            {
                XImeMode mode = {};
                mode.size = sizeof(mode); mode.version = XIME_ABI_VERSION;
                mode.session = session.session; mode.mode = engine.mode;
                if (xapi_ImeSetMode(&mode) < 0) engine.mode = old_mode;
            }
            xapi_ImeUpdateUiV2(&ui);
            bool accepted = xapi_ImeReplyEventV2(&reply) == 0;
            engine.accepted(event.sequence, accepted);
            if (!accepted) engine.reset();
            ++events;
            if (accepted && reply.action == XIME_REPLY_COMMIT_UTF8 && storage_ready && !saving)
                saving = save_model(engine, session.session, generation, buffer);
        }
        if (idle_ticks >= 40 || events >= 128)
        {
            idle_ticks = events = 0;
            if (saving)
            {
                XImeUserData status = data_request(XIME_DATA_STATUS, session.session);
                int64_t stored = xapi_ImeUserData(&status);
                if (!(status.flags & XIME_DATA_PENDING))
                {
                    saving = false;
                    if (stored == -ESTALE && buffer)
                    {
                        engine.reset();
                        storage_ready = load_model(engine, session.session, buffer, &generation);
                    }
                    else if (stored < 0) engine.model.dirty = true;
                }
            }
            if (storage_ready && !saving) saving = save_model(engine, session.session, generation, buffer);
        }
    }
    free(buffer);
    return 0;
}
