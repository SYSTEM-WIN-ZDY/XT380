#include <highlight_notice.h>
#include <cpu/lock.h>
#include <errno.h>
#include <ime_utf8.h>
#include <syscall/xapi_user.h>
#include <user/user.h>

namespace
{

constexpr unsigned kCapacity = 128;
constexpr unsigned kWarningReserve = 16;
constexpr unsigned kPriorityCount = 7;
spin_t queue_lock = SPIN_INIT;
HighlightNotice *heads[kPriorityCount] = {};
HighlightNotice *tails[kPriorityCount] = {};
unsigned outstanding;
uint64_t next_sequence;
uint64_t session_epoch = 1;
bool backend_available;

static int notice_priority(uint32_t style, bool privileged)
{
    switch (style)
    {
    case XHIGHLIGHT_WARNING: return privileged ? 0 : -EPERM;
    case XHIGHLIGHT_ALERT: return privileged ? 1 : -EPERM;
    case XHIGHLIGHT_REMINDER: return privileged ? 2 : 3;
    case XHIGHLIGHT_IMPORTANT: return privileged ? 4 : 5;
    case XHIGHLIGHT_SUCCESS: return 6;
    default: return -EINVAL;
    }
}

static bool valid_locked(const HighlightNotice *notice)
{
    return backend_available && (!notice->session || notice->session == session_epoch);
}

static void free_list(HighlightNotice *list)
{
    while (list)
    {
        HighlightNotice *next = list->next;
        free(list);
        list = next;
    }
}

static int submit(uint32_t style, int priority, const char *text, bool from_user)
{
    if (priority < 0) return priority;
    if (!text) return -EFAULT;
    uint64_t epoch = 0;
    spin_lock(&queue_lock);
    bool available = backend_available;
    if (from_user) epoch = session_epoch;
    spin_unlock(&queue_lock);
    if (!available) return -ENODEV;

    HighlightNotice *notice = (HighlightNotice *)malloc(sizeof(HighlightNotice));
    if (!notice) return -ENOMEM;
    memset(notice, 0, sizeof(*notice));
    notice->style = style;
    notice->priority = (uint32_t)priority;
    notice->session = epoch;

    // All memory accesses, UTF-8 checks and allocations precede publication.
    page_directory_t *directory = from_user ? xapi_current_pagedir() : NULL;
    int result = -ENAMETOOLONG;
    for (size_t i = 0; i <= XHIGHLIGHT_TEXT_MAX; ++i)
    {
        char ch;
        if (from_user)
        {
            if (!directory || !copy_from_user_pagedir(directory, &ch, text + i, 1))
            {
                result = -EFAULT;
                break;
            }
        }
        else ch = text[i];
        notice->text[i] = ch;
        if (!ch)
        {
            result = i && ime_utf8_valid(notice->text, i + 1) ? 0 : -EINVAL;
            break;
        }
        if ((unsigned char)ch < 0x20 || ch == 0x7f) notice->text[i] = ' ';
    }
    if (result < 0)
    {
        free(notice);
        return result;
    }

    spin_lock(&queue_lock);
    if (!backend_available) result = -ENODEV;
    else if (epoch && epoch != session_epoch) result = -EAGAIN;
    else if (outstanding >= (style == XHIGHLIGHT_WARNING ? kCapacity : kCapacity - kWarningReserve))
        result = -EAGAIN;
    else
    {
        notice->sequence = ++next_sequence;
        notice->queued = true;
        if (tails[priority]) tails[priority]->next = notice;
        else heads[priority] = notice;
        tails[priority] = notice;
        ++outstanding;
    }
    spin_unlock(&queue_lock);
    if (result < 0) free(notice);
    return result;
}

} // namespace

int highlight_notice_post(uint32_t style, const char *text)
{
    return submit(style, notice_priority(style, true), text, false);
}

int highlight_notice_post_user(uint64_t style, uint64_t text)
{
    if (style > 0xffffffffULL) return -EINVAL;
    tcb_t task = get_current_task();
    if (!task || !task->parent_group || !task->user_info) return -ESRCH;
    // Admin also maps to UID 0 in this OS; only these explicit types are X.
    UserType type = task->user_info->user_type;
    bool privileged = type == XUT_Root || type == XUT_System;
    return submit((uint32_t)style, notice_priority((uint32_t)style, privileged), (const char *)text, true);
}

void highlight_notice_set_backend(bool available)
{
    HighlightNotice *garbage = NULL;
    spin_lock(&queue_lock);
    backend_available = available;
    if (!available)
    {
        for (unsigned i = 0; i < kPriorityCount; ++i)
        {
            for (HighlightNotice *item = heads[i]; item; item = item->next) --outstanding;
            if (tails[i]) tails[i]->next = garbage;
            if (heads[i]) garbage = heads[i];
            heads[i] = tails[i] = NULL;
        }
    }
    spin_unlock(&queue_lock);
    free_list(garbage);
}

void highlight_notice_reset_session()
{
    HighlightNotice *garbage = NULL;
    spin_lock(&queue_lock);
    if (++session_epoch == 0) ++session_epoch;
    for (unsigned i = 0; i < kPriorityCount; ++i)
    {
        HighlightNotice **link = &heads[i];
        tails[i] = NULL;
        while (*link)
        {
            HighlightNotice *item = *link;
            if (item->session)
            {
                *link = item->next;
                item->next = garbage;
                garbage = item;
                --outstanding;
            }
            else
            {
                tails[i] = item;
                link = &item->next;
            }
        }
    }
    spin_unlock(&queue_lock);
    free_list(garbage);
}

bool highlight_notice_session_valid(uint64_t session)
{
    spin_lock(&queue_lock);
    bool valid = backend_available && (!session || session == session_epoch);
    spin_unlock(&queue_lock);
    return valid;
}

bool highlight_notice_pending(bool warnings_only)
{
    bool pending = false;
    spin_lock(&queue_lock);
    for (unsigned i = 0; i < (warnings_only ? 1U : kPriorityCount); ++i)
        pending = pending || heads[i] != NULL;
    spin_unlock(&queue_lock);
    return pending;
}

HighlightNotice *highlight_notice_take()
{
    HighlightNotice *notice = NULL;
    spin_lock(&queue_lock);
    for (unsigned i = 0; i < kPriorityCount; ++i)
    {
        if (!heads[i]) continue;
        notice = heads[i];
        heads[i] = notice->next;
        if (!heads[i]) tails[i] = NULL;
        notice->next = NULL;
        notice->queued = false;
        break;
    }
    spin_unlock(&queue_lock);
    return notice;
}

void highlight_notice_requeue(HighlightNotice *notice)
{
    if (!notice) return;
    spin_lock(&queue_lock);
    bool valid = valid_locked(notice);
    if (valid && !notice->queued)
    {
        // Reinsert by original sequence so a warning never makes an older
        // interrupted request fall behind newer requests of its own priority.
        unsigned priority = notice->priority;
        HighlightNotice **link = &heads[priority];
        while (*link && (*link)->sequence < notice->sequence) link = &(*link)->next;
        notice->next = *link;
        *link = notice;
        notice->queued = true;
        if (!notice->next) tails[priority] = notice;
    }
    spin_unlock(&queue_lock);
    if (!valid) highlight_notice_release(notice);
}

void highlight_notice_release(HighlightNotice *notice)
{
    if (!notice) return;
    spin_lock(&queue_lock);
    --outstanding;
    spin_unlock(&queue_lock);
    free(notice);
}
