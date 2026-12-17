#include <user/permissions.h>
#include <screen_capture.h>
#include <input_method.h>
#include <input_method_platform.h>
#include <highlight_notice.h>
#include <dlinker.h>
#include <atom_queue.h>
#include <cpu/regio.h>
#include <fs/vfs/vfs.h>
#include <lock_queue.h>
#include <mm/alloc/alloc.h>
#include <mm/hhdm.h>
#include <mm/lazyalloc.h>
#include <mm/page.h>
#include <mutex.h>
#include <ps2/mouse.h>
#include <proto.hpp>
#include <rtc.h>
#include <serial_overlay.h>
#include <stdio.h>
#include <syscall/pxapi.h>
#include <syscall/message_queue.h>
#include <syscall/syscall.h>
#include <task/pcb.h>
#include <task/scheduler.h>
#include <user/ctrlmenu.h>
#include <user/user.h>
#include <user/ui_language.h>
#include <xapi_xml.h>
#include <xapi_json.h>
#include <clipboard.h>

extern UserInfo *current_user;

// Authentication already links this pure, reentrant SHA-256 implementation.
// Graphics verifies cataloged font bytes before passing them to stb.
extern "C" int mbedtls_sha256(const unsigned char *input, size_t length, unsigned char output[32], int is224);
EXPORT_SYMBOL(mbedtls_sha256);
EXPORT_SYMBOL(memmove);
EXPORT_SYMBOL(scheduler_is_enabled);

EXPORT_SYMBOL(screen_capture_begin);
EXPORT_SYMBOL(ui_language_snapshot);
EXPORT_SYMBOL(screen_capture_end);
EXPORT_SYMBOL(screen_capture_register_mapping);
EXPORT_SYMBOL(screen_capture_post_notice);

EXPORT_SYMBOL(highlight_notice_post);
EXPORT_SYMBOL(clipboard_publish);
EXPORT_SYMBOL(clipboard_set_text);
EXPORT_SYMBOL(clipboard_begin_paste);
EXPORT_SYMBOL(clipboard_info);
EXPORT_SYMBOL(clipboard_read);
EXPORT_SYMBOL(clipboard_finish);
EXPORT_SYMBOL(clipboard_cancel_window);
EXPORT_SYMBOL(clipboard_expire);
EXPORT_SYMBOL(highlight_notice_set_backend);
EXPORT_SYMBOL(highlight_notice_session_valid);
EXPORT_SYMBOL(highlight_notice_pending);
EXPORT_SYMBOL(highlight_notice_take);
EXPORT_SYMBOL(highlight_notice_requeue);
EXPORT_SYMBOL(highlight_notice_release);

EXPORT_SYMBOL(chartorune);
EXPORT_SYMBOL(alloc_frames);
EXPORT_SYMBOL(free_frames);
EXPORT_SYMBOL(atom_pop);
EXPORT_SYMBOL(atom_push);
EXPORT_SYMBOL(init_atom_queue);
EXPORT_SYMBOL(create_message_thread);
EXPORT_SYMBOL(create_user_process_from_file);
EXPORT_SYMBOL(create_user_process_singleton_from_file);
EXPORT_SYMBOL(create_authenticated_session_process);
EXPORT_SYMBOL(create_authenticated_session_singleton_process);
EXPORT_SYMBOL(xj380_launch_control_center);
EXPORT_SYMBOL(delay_ms);
EXPORT_SYMBOL(delay_s_hp);
EXPORT_SYMBOL(scheduler_task_referenced);
EXPORT_SYMBOL(do_message);
EXPORT_SYMBOL(message_window_channel_valid);
EXPORT_SYMBOL(message_post_window);
EXPORT_SYMBOL(message_post_notification);
EXPORT_SYMBOL(mutex_lock);
EXPORT_SYMBOL(mutex_lock_recoverable);
EXPORT_SYMBOL(mutex_unlock);
EXPORT_SYMBOL(mutex_abort_for_process);
EXPORT_SYMBOL(process_close_window_thread);
EXPORT_SYMBOL(kill_thread);
EXPORT_SYMBOL(lazy_tryalloc);
EXPORT_SYMBOL(translate_address);
EXPORT_SYMBOL(vfs_cwd_path_build);
EXPORT_SYMBOL(init_notify_message);
EXPORT_SYMBOL(init_xuls);
EXPORT_SYMBOL(inb);
EXPORT_SYMBOL(outb);
EXPORT_SYMBOL(send_eoi);
EXPORT_SYMBOL(mouse_transform_wheel_delta);
EXPORT_SYMBOL(sys_close);
EXPORT_SYMBOL(sys_pipe2);
EXPORT_SYMBOL(user_session_use_root);
EXPORT_SYMBOL(user_session_is_ready);
EXPORT_SYMBOL(user_session_set_ready);
EXPORT_SYMBOL(user_uid);
EXPORT_SYMBOL(page_table_get_flags);
EXPORT_SYMBOL(get_physical_memory_offset);
EXPORT_SYMBOL(write_serial_dec);
EXPORT_SYMBOL(serial_overlay_redraw);
EXPORT_SYMBOL(serial_overlay_redraw_part);
EXPORT_SYMBOL(serial_overlay_show_now);
EXPORT_SYMBOL(serial_overlay_set_target);
EXPORT_SYMBOL(serial_overlay_set_buffered_target);
EXPORT_SYMBOL(serial_overlay_present_bounds);
EXPORT_SYMBOL(serial_overlay_present_frame);
EXPORT_SYMBOL(serial_overlay_present_generation);
EXPORT_SYMBOL(serial_overlay_request_toggle);
EXPORT_SYMBOL(serial_overlay_service_visibility);
EXPORT_SYMBOL(utflen);
EXPORT_SYMBOL(vfs_write);
EXPORT_SYMBOL(vfs_mkfile);
EXPORT_SYMBOL(vfs_resize);
EXPORT_SYMBOL(vfs_delete);
EXPORT_SYMBOL(vwprintf);
EXPORT_SYMBOL(found_pcb);
EXPORT_SYMBOL(queue_get);
EXPORT_SYMBOL(time_read);
EXPORT_SYMBOL(mktime);
EXPORT_SYMBOL(realloc);
EXPORT_SYMBOL(fopen);
EXPORT_SYMBOL(fclose);
EXPORT_SYMBOL(feof);
EXPORT_SYMBOL(ferror);
EXPORT_SYMBOL(fgetc);
EXPORT_SYMBOL(fread);
EXPORT_SYMBOL(fseek);
EXPORT_SYMBOL(ftell);
EXPORT_SYMBOL(ungetc);
EXPORT_SYMBOL(xapi_parseXml);
EXPORT_SYMBOL(xapi_freeXmlTree);
EXPORT_SYMBOL_OBJECT(current_user);

EXPORT_SYMBOL(ime_enable);
EXPORT_SYMBOL(ime_install_platform);
EXPORT_SYMBOL(ime_valid_id);
EXPORT_SYMBOL(xapi_parseJson);
EXPORT_SYMBOL(xapi_freeJsonDocument);
EXPORT_SYMBOL(xapi_jsonObjectGet);
EXPORT_SYMBOL(ime_service);
EXPORT_SYMBOL(ime_set_focus);
EXPORT_SYMBOL(ime_set_modifiers);
EXPORT_SYMBOL(ime_reset_input);
EXPORT_SYMBOL(ime_take_delivery);
EXPORT_SYMBOL(ime_filter_wayland_key);
EXPORT_SYMBOL(ime_take_key_delivery);
EXPORT_SYMBOL(ime_snapshot_ui);
EXPORT_SYMBOL(ime_candidate_click);
EXPORT_SYMBOL(do_message_unfiltered);
EXPORT_SYMBOL(ime_set_text_sink);

EXPORT_SYMBOL(ime_snapshot_ui_v2);
EXPORT_SYMBOL(ime_snapshot_mode_notice);
EXPORT_SYMBOL(ime_ui_action);

EXPORT_SYMBOL(permissions_prompt);
EXPORT_SYMBOL(permissions_session_name);
EXPORT_SYMBOL(permissions_answer);
EXPORT_SYMBOL(permissions_set_backend);

EXPORT_SYMBOL(vfs_check_access);
EXPORT_SYMBOL(vfs_last_error);
