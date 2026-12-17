#include "app.h"

namespace gallery {

struct Message
{
    UINT64 type, high, low;
};
static Message  messages[512];
static unsigned read_index, write_index;
static bool     overflow;

void receive_message(UINT64 type, UINT64 high, UINT64 low)
{
    if (type != MSG_CHAR && type != MSG_KEYDOWN && type != MSG_KEYUP && type != MSG_MOVE && type != MSG_RESIZE &&
        type != MSG_LBUTTON_PRESS && type != MSG_LBUTTONUP && type != MSG_LBUTTON && type != MSG_ROLLER)
        return;
    unsigned write = __atomic_load_n(&write_index, __ATOMIC_RELAXED);
    unsigned next  = (write + 1) % 512;
    if (next == __atomic_load_n(&read_index, __ATOMIC_ACQUIRE))
    {
        // Consent and FileDialog can pause the UI. Never block their message
        // thread; overflow cancels gestures rather than replaying stale clicks.
        __atomic_store_n(&overflow, true, __ATOMIC_RELEASE);
        return;
    }
    messages[write] = {type, high, low};
    __atomic_store_n(&write_index, next, __ATOMIC_RELEASE);
}

void discard_input()
{
    __atomic_store_n(&read_index, __atomic_load_n(&write_index, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    __atomic_store_n(&overflow, false, __ATOMIC_RELEASE);
}

void process_messages(App &app)
{
    for (unsigned batch = 0; batch < 128; ++batch)
    {
        if (__atomic_exchange_n(&overflow, false, __ATOMIC_ACQ_REL))
        {
            discard_input();
            app.reset_input();
            return;
        }
        unsigned read = __atomic_load_n(&read_index, __ATOMIC_RELAXED);
        if (read == __atomic_load_n(&write_index, __ATOMIC_ACQUIRE)) return;
        Message message = messages[read];
        __atomic_store_n(&read_index, (read + 1) % 512, __ATOMIC_RELEASE);
        app.message(message.type, message.high, message.low);
    }
}

} // namespace gallery

extern "C" int main(int argc, char *argv[], char *envp[])
{
    (void)argc;
    (void)argv;
    (void)envp;
    gallery::App app;
    if (!app.initialize()) return 1;
    SetMsgPrcor(app.window, gallery::receive_message);
    app.render();
    // The explanatory welcome screen is visible before trusted system consent.
    app.request_access();
    while (true)
    {
        gallery::process_messages(app);
        app.tick();
        if (app.repaint) app.render();
        xapi_Sleep(12);
    }
}
