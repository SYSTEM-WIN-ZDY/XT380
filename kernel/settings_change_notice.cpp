#include <highlight_notice.h>
#include <cpu/lock.h>
#include <ime_utf8.h>
#include <krlibc.h>
#include <proto.hpp>
#include <stdio.h>
#include <user/i18n.h>
#include <user/ui_language.h>

namespace
{
constexpr unsigned kWriterCount = 64;
constexpr uint64_t kMergeNs = 2000000000ULL;
struct SettingsWriter
{
    uint64_t pid, generation, last_notice;
    bool occupied, posting, delivered;
    char application[32];
};
spin_t settings_notice_lock = SPIN_INIT;
SettingsWriter writers[kWriterCount] = {};
uint64_t next_generation;
} // namespace

void permissions_settings_write_notice(const char *application, uint64_t pid)
{
    char name[32];
    strncpy(name, application ? application : "", sizeof(name) - 1);
    name[sizeof(name) - 1] = 0;
    bool unnamed = !name[0] || !ime_utf8_valid(name, sizeof(name));
    if (unnamed) strcpy(name, "应用程序"); // Stable deduplication identity, independent of UI language.
    for (char *p = name; *p; ++p)
        if ((unsigned char)*p < 0x20 || *p == 0x7f) *p = ' ';

    uint64_t now = nanoTime(), generation = 0;
    unsigned slot = kWriterCount;
    spin_lock(&settings_notice_lock);
    for (unsigned i = 0; i < kWriterCount; ++i)
    {
        if (writers[i].occupied && writers[i].pid == pid && !strcmp(writers[i].application, name))
        {
            slot = i;
            break;
        }
    }
    if (slot < kWriterCount)
    {
        SettingsWriter &writer = writers[slot];
        if (writer.posting || (writer.delivered && now - writer.last_notice < kMergeNs))
        {
            spin_unlock(&settings_notice_lock);
            return;
        }
    }
    else
    {
        // Reuse an idle slot. In-flight publishers keep their reservation until
        // queue admission returns; no slow work occurs under this short lock.
        for (unsigned i = 0; i < kWriterCount; ++i)
            if (!writers[i].posting && (!writers[i].occupied || slot == kWriterCount ||
                                       writers[i].last_notice < writers[slot].last_notice))
            {
                slot = i;
                if (!writers[i].occupied) break;
            }
    }
    if (slot < kWriterCount)
    {
        SettingsWriter &writer = writers[slot];
        writer.pid = pid;
        writer.generation = generation = ++next_generation;
        writer.occupied = writer.posting = true;
        writer.delivered = false;
        strcpy(writer.application, name);
    }
    spin_unlock(&settings_notice_lock);

    char message[128];
    int language = ui_language_snapshot();
    const char *display_name = unnamed ? xj380_translate(language, "system_notices.application", NULL) : name;
    snprintf(message, sizeof(message), xj380_translate(language, "system_notices.settings_changed", NULL), display_name);
    // A trusted kernel ALERT is required even when the writer is Visitor/Custom
    // with an explicitly granted CS bit. It must not use the user notice API.
    int result = highlight_notice_post(XHIGHLIGHT_ALERT, message);
    if (slot < kWriterCount)
    {
        spin_lock(&settings_notice_lock);
        SettingsWriter &writer = writers[slot];
        if (writer.generation == generation)
        {
            writer.posting = false;
            writer.delivered = result == 0;
            writer.last_notice = now;
        }
        spin_unlock(&settings_notice_lock);
    }
    if (result < 0)
        write_serial_fmt("Settings change ALERT could not be queued: pid=%llu error=%d\n",
                         (unsigned long long)pid, result);
}
