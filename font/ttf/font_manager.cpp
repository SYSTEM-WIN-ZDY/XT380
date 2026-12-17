#include "font_catalog.h"
#include "font_file.h"
#include <cpu/lock.h>
#include <errno.h>
#include <krlibc.h>
#include <task/pcb.h>
#include <task/scheduler.h>
#include <ttf_font.h>

extern stbtt_fontinfo font;
extern stbtt_fontinfo font_c;

namespace {
constexpr unsigned FONT_COUNT   = sizeof(trusted_fonts) / sizeof(trusted_fonts[0]);
constexpr unsigned HANDLE_COUNT = 1024;

struct FontResource
{
    TTFLoadedFont file;
    uint64_t      generation;
    unsigned      references, pins;
    bool          resident;
};

struct FontHandle
{
    void         *owner, *image;
    uint64_t      token, address;
    FontResource *resource;
    uint32_t      role;
};

struct FontTicket
{
    FontTicket   *next;
    tcb_t         task;
    void         *image;
    FontResource *resource;
    TTFLoadedFont pending;
};

struct RetiredFont
{
    TTFLoadedFont file;
    uint64_t      generation;
};

FontResource resources[FONT_COUNT] = {};
FontHandle   handles[HANDLE_COUNT] = {};
FontTicket  *tickets               = nullptr;
spin_t       registry_lock         = SPIN_INIT;
uint64_t     next_token = 1, next_generation = 2;

void initialize_resident_fonts()
{
    // The existing boot path owns F/C buffers. Their lifetime remains system-wide.
    if (!resources[XTEXT_FONT_UI].file.buffer && font.data)
    {
        resources[XTEXT_FONT_UI].file.info   = font;
        resources[XTEXT_FONT_UI].file.buffer = (char *)font.data;
        resources[XTEXT_FONT_UI].generation  = 1;
        resources[XTEXT_FONT_UI].resident    = true;
    }
    if (!resources[XTEXT_FONT_MONO].file.buffer && font_c.data)
    {
        resources[XTEXT_FONT_MONO].file.info   = font_c;
        resources[XTEXT_FONT_MONO].file.buffer = (char *)font_c.data;
        resources[XTEXT_FONT_MONO].generation  = 1;
        resources[XTEXT_FONT_MONO].resident    = true;
    }
}

void collect_retired(RetiredFont retired[FONT_COUNT])
{
    // Detach under the registry lock; cache invalidation and frame frees happen afterward.
    for (unsigned i = 0; i < FONT_COUNT; ++i)
    {
        FontResource &resource = resources[i];
        if (!resource.file.buffer || resource.references || resource.pins || resource.resident) continue;
        retired[i]    = {resource.file, resource.generation};
        resource.file = {};
    }
}

void free_retired(RetiredFont retired[FONT_COUNT])
{
    for (unsigned i = 0; i < FONT_COUNT; ++i)
    {
        if (!retired[i].file.buffer) continue;
        ttf_text_forget_font((const unsigned char *)retired[i].file.buffer, retired[i].generation);
        ttf_free_font_file(&retired[i].file);
    }
}

void detach_ticket(FontTicket *ticket)
{
    FontTicket **link = &tickets;
    while (*link && *link != ticket)
        link = &(*link)->next;
    if (*link) *link = ticket->next;
}

int acquire_asset(uint32_t role, bool resident, TTFFontFace *face)
{
    if (role >= FONT_COUNT || !face) return -EINVAL;
    *face = {};
    // Runtime font I/O is preemptible. Boot-time F/C initialization keeps its existing path.
    if (!scheduler_is_enabled()) return -EAGAIN;
    FontTicket *ticket = (FontTicket *)calloc(1, sizeof(FontTicket));
    if (!ticket) return -ENOMEM;
    ticket->task  = get_current_task();
    ticket->image = ticket->task && ticket->task->parent_group ? ticket->task->parent_group->pagedir : nullptr;
    spin_lock(&registry_lock);
    initialize_resident_fonts();
    ticket->next           = tickets;
    tickets                = ticket;
    FontResource &resource = resources[role];
    bool          loaded   = resource.file.buffer != nullptr;
    if (loaded)
    {
        ++resource.pins;
        resource.resident |= resident;
        ticket->resource   = &resource;
    }
    spin_unlock(&registry_lock);

    if (!loaded)
    {
        // A pending allocation is tracked before VFS/decoding. Quiescent exit can
        // reclaim abandoned loads; concurrent successful loads share one published face.
        int result = ttf_load_trusted_font(role, &ticket->pending);
        if (result < 0)
        {
            spin_lock(&registry_lock);
            detach_ticket(ticket);
            spin_unlock(&registry_lock);
            ttf_free_font_file(&ticket->pending);
            free(ticket);
            return result;
        }
        spin_lock(&registry_lock);
        if (!resource.file.buffer)
        {
            resource.file       = ticket->pending;
            ticket->pending     = {};
            resource.generation = next_generation++;
        }
        ++resource.pins;
        resource.resident |= resident;
        ticket->resource   = &resource;
        spin_unlock(&registry_lock);
        ttf_free_font_file(&ticket->pending);
    }
    *face = {&resource.file.info, resource.generation, role, ticket};
    return 0;
}

FontHandle *find_handle(void *owner, void *image, uint64_t token)
{
    if (!token) return nullptr;
    for (FontHandle &entry : handles)
        if (entry.token == token && entry.owner == owner && entry.image == image) return &entry;
    return nullptr;
}

void release_handles(void *owner, void *image, bool all_images)
{
    RetiredFont retired[FONT_COUNT] = {};
    spin_lock(&registry_lock);
    for (FontHandle &entry : handles)
    {
        if (entry.owner != owner || (!all_images && entry.image != image)) continue;
        if (entry.resource) --entry.resource->references;
        entry = {};
    }
    collect_retired(retired);
    spin_unlock(&registry_lock);
    free_retired(retired);
}
} // namespace

int ttf_font_acquire(uint32_t role, TTFFontFace *face)
{
    if (!face || role >= FONT_COUNT) return -EINVAL;
    // Most native text remains allocation-free at face acquisition, including early UI.
    if (role == XTEXT_FONT_UI || role == XTEXT_FONT_MONO)
    {
        stbtt_fontinfo *info = role == XTEXT_FONT_UI ? &font : &font_c;
        *face                = {info, 1, role, nullptr};
        return info->data && info->numGlyphs > 0 ? 0 : -ENOENT;
    }
    return acquire_asset(role, true, face);
}

int ttf_font_acquire_specified(void *owner, void *image, uint64_t handle, TTFFontFace *face)
{
    if (!owner || !image || !face) return -EINVAL;
    *face              = {};
    FontTicket *ticket = (FontTicket *)calloc(1, sizeof(FontTicket));
    if (!ticket) return -ENOMEM;
    ticket->task  = get_current_task();
    ticket->image = image;
    spin_lock(&registry_lock);
    FontHandle *entry = find_handle(owner, image, handle);
    if (!entry || !entry->resource)
    {
        spin_unlock(&registry_lock);
        free(ticket);
        return -EBADF;
    }
    ticket->resource = entry->resource;
    ++ticket->resource->pins;
    ticket->next = tickets;
    tickets      = ticket;
    *face        = {&ticket->resource->file.info, ticket->resource->generation, entry->role, ticket};
    spin_unlock(&registry_lock);
    return 0;
}

void ttf_font_release(TTFFontFace *face)
{
    if (!face || !face->ticket) return;
    FontTicket *ticket              = (FontTicket *)face->ticket;
    *face                           = {};
    RetiredFont retired[FONT_COUNT] = {};
    spin_lock(&registry_lock);
    detach_ticket(ticket);
    if (ticket->resource) --ticket->resource->pins;
    collect_retired(retired);
    spin_unlock(&registry_lock);
    ttf_free_font_file(&ticket->pending);
    free(ticket);
    free_retired(retired);
}

int ttf_font_load(void *owner, void *image, uint64_t address, const char *name, XTTF *out)
{
    if (!owner || !image || !address || !name || !out) return -EINVAL;
    unsigned role = FONT_COUNT;
    for (unsigned i = 0; i < FONT_COUNT; ++i)
        if (!strcmp(name, trusted_fonts[i].name)) role = i;
    if (role == FONT_COUNT) return -ENOENT;

    spin_lock(&registry_lock);
    FontHandle *reserved = nullptr;
    for (FontHandle &entry : handles)
    {
        if (entry.owner == owner && entry.image == image && entry.address == address)
        {
            spin_unlock(&registry_lock);
            return -EBUSY;
        }
        if (!entry.token && !reserved) reserved = &entry;
    }
    if (!reserved || next_token == 0)
    {
        spin_unlock(&registry_lock);
        return -ENFILE;
    }
    uint64_t token = next_token++;
    *reserved      = {owner, image, token, address, nullptr, role};
    spin_unlock(&registry_lock);

    TTFFontFace face   = {};
    int         result = acquire_asset(role, false, &face);
    spin_lock(&registry_lock);
    FontHandle *entry = find_handle(owner, image, token);
    if (result == 0 && entry)
    {
        entry->resource = ((FontTicket *)face.ticket)->resource;
        ++entry->resource->references;
        *out = {sizeof(*out), XTTF_VERSION, token, role, 0, trusted_fonts[role].bytes};
    }
    else
    {
        if (entry) *entry = {};
        if (result == 0) result = -EBADF;
    }
    spin_unlock(&registry_lock);
    ttf_font_release(&face);
    return result;
}

int ttf_font_unload(void *owner, void *image, uint64_t handle)
{
    RetiredFont retired[FONT_COUNT] = {};
    spin_lock(&registry_lock);
    FontHandle *entry = find_handle(owner, image, handle);
    if (!entry || !entry->resource)
    {
        spin_unlock(&registry_lock);
        return -EBADF;
    }
    --entry->resource->references;
    *entry = {};
    collect_retired(retired);
    spin_unlock(&registry_lock);
    free_retired(retired);
    return 0;
}

void ttf_font_process_exec(void *owner, void *old_image)
{
    // In-flight callers retain their tickets; only handles of the old image are revoked.
    release_handles(owner, old_image, false);
}

void ttf_font_process_exit(void *owner)
{
    if (!owner) return;
    release_handles(owner, nullptr, true);
    FontTicket *abandoned           = nullptr;
    RetiredFont retired[FONT_COUNT] = {};
    spin_lock(&registry_lock);
    FontTicket **link = &tickets;
    while (*link)
    {
        FontTicket *ticket = *link;
        if (ticket->task && ticket->task->parent_group == owner)
        {
            *link = ticket->next;
            if (ticket->resource) --ticket->resource->pins;
            ticket->next = abandoned;
            abandoned    = ticket;
        }
        else
            link = &ticket->next;
    }
    collect_retired(retired);
    spin_unlock(&registry_lock);
    // The provider calls this hook only after all owner threads are quiescent.
    while (abandoned)
    {
        FontTicket *next = abandoned->next;
        ttf_free_font_file(&abandoned->pending);
        free(abandoned);
        abandoned = next;
    }
    free_retired(retired);
}

int ttf_font_process_fork(void *parent, void *child, void *child_image)
{
    if (!parent || !child || !child_image) return -EINVAL;
    void *parent_image = ((pcb_t)parent)->pagedir;
    spin_lock(&registry_lock);
    unsigned needed = 0, available = 0;
    for (const FontHandle &entry : handles)
    {
        if (entry.owner == parent && entry.image == parent_image && entry.resource) ++needed;
        if (!entry.token) ++available;
    }
    if (needed > available)
    {
        spin_unlock(&registry_lock);
        return -ENFILE;
    }
    unsigned slot = 0;
    for (unsigned i = 0; i < HANDLE_COUNT; ++i)
    {
        const FontHandle inherited = handles[i];
        if (inherited.owner != parent || inherited.image != parent_image || !inherited.resource) continue;
        while (handles[slot].token)
            ++slot;
        handles[slot]       = inherited;
        handles[slot].owner = child;
        handles[slot].image = child_image;
        ++inherited.resource->references;
    }
    spin_unlock(&registry_lock);
    return 0;
}
