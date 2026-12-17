#pragma once

#include <stdint.h>
#include <xhighlight.h>

// Kernel-owned immutable payload; only next/queued are changed under the queue
// lock. A checked-out request still occupies its capacity slot until release.
struct HighlightNotice
{
    HighlightNotice *next;
    uint64_t sequence;
    uint64_t session; // Zero for trusted kernel notices; otherwise a session epoch.
    uint32_t style;
    uint32_t priority;
    bool queued;
    char text[XHIGHLIGHT_TEXT_MAX + 1];
};

// Thread-context entry points. The kernel API always submits as class X;
// forwarding user requests must use post_user so their identity is checked.
int highlight_notice_post(uint32_t style, const char *text);
int highlight_notice_post_user(uint64_t style, uint64_t text);

// The graphics consumer owns checked-out requests. These calls never render
// and never retain user or process pointers. Requeue preserves the sequence.
void highlight_notice_set_backend(bool available);
void highlight_notice_reset_session();
bool highlight_notice_session_valid(uint64_t session);
bool highlight_notice_pending(bool warnings_only = false);
HighlightNotice *highlight_notice_take();
void highlight_notice_requeue(HighlightNotice *notice);
void highlight_notice_release(HighlightNotice *notice);
