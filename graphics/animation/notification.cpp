#include <graphics/animation_notification.h>
#include <syscall/message_queue.h>
#include <xanimation.h>

bool animation_notification_channel(WINDOWLS *window, uint64_t *inode_out)
{
    if (!window || !window->WinMPf || !inode_out) return false;
    return message_window_channel_valid(window->w_task, inode_out);
}

bool animation_try_notify(WINDOWLS *window, uint64_t animation_id, uint64_t tag, uint64_t expected_pipe_inode)
{
    if (!window || !window->WinMPf) return false;
    MessageInfoFormat message = {};
    message.WinMpf = window->WinMPf;
    message.msg_type = MSG_ANIMATION;
    message.hData = animation_id;
    message.lData = tag;
    return message_post_window(window->w_task, message, expected_pipe_inode) == 0;
}
