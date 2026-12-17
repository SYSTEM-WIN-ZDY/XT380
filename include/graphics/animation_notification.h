#pragma once

#include <graphics/window/window.h>
#include <stdint.h>

// The caller holds window_lifetime_lock(), pinning the window and its owner.
// Record the channel identity at animation creation; descriptor numbers alone
// are insufficient because an application can close and reuse them.
bool animation_notification_channel(WINDOWLS *window, uint64_t *inode_out);

// Writes one complete message or returns false immediately when the pipe is
// unavailable/full. The animation manager coalesces updates and retries later.
bool animation_try_notify(WINDOWLS *window, uint64_t animation_id, uint64_t tag, uint64_t expected_pipe_inode);
