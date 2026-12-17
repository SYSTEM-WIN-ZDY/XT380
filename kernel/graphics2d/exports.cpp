#include <dlinker.h>
#include <graphics/accel2d.h>
#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_driver.h>
#include <graphics/accel2d_driver3.h>
#include <graphics/accel2d_image.h>
#include <graphics/render_capture.h>
#include <graphics/retained_image.h>

EXPORT_SYMBOL(g2d_surface_wrap);
EXPORT_SYMBOL(g2d_view_init_packed);
EXPORT_SYMBOL(g2d_surface_create);
EXPORT_SYMBOL(g2d_surface_create_device_target);
EXPORT_SYMBOL(g2d_surface_retain);
EXPORT_SYMBOL(g2d_surface_release);
EXPORT_SYMBOL(g2d_cpu_begin);
EXPORT_SYMBOL(g2d_cpu_end);
EXPORT_SYMBOL(g2d_cpu_end_regions);
EXPORT_SYMBOL(g2d_surface_content_version);
EXPORT_SYMBOL(g2d_surface_describe);
EXPORT_SYMBOL(g2d_query_cpu);
EXPORT_SYMBOL(g2d_query_recording);
EXPORT_SYMBOL(g2d_execute);
EXPORT_SYMBOL(g2d_fill_rect);
EXPORT_SYMBOL(g2d_blit);
EXPORT_SYMBOL(g2d_composite);
EXPORT_SYMBOL(g2d_blend_coverage);
EXPORT_SYMBOL(g2d_register_driver);
EXPORT_SYMBOL(g2d_unregister_driver);
EXPORT_SYMBOL(g2d_runtime_start);
EXPORT_SYMBOL(g2d_submit);
EXPORT_SYMBOL(g2d_fence_retain);
EXPORT_SYMBOL(g2d_fence_release);
EXPORT_SYMBOL(g2d_fence_poll);
EXPORT_SYMBOL(g2d_fence_info);
EXPORT_SYMBOL(g2d_fence_wait);
EXPORT_SYMBOL(g2d_fence_cancel);
EXPORT_SYMBOL(g2d_cpu_wait_begin);
EXPORT_SYMBOL(g2d_service);
EXPORT_SYMBOL(g2d_queue_stats);
EXPORT_SYMBOL(g2d_submit_frame);
EXPORT_SYMBOL(g2d_submit_device_frame);
EXPORT_SYMBOL(g2d_submit_device_frame_timed);
EXPORT_SYMBOL(g2d_device_frame_timing);
EXPORT_SYMBOL(g2d_register_driver3);
EXPORT_SYMBOL(g2d_trim_device_cache);
EXPORT_SYMBOL(g2d_device_stats);
EXPORT_SYMBOL(g2d_register_display);
EXPORT_SYMBOL(g2d_submit_present);
EXPORT_SYMBOL(g2d_present_surface);
EXPORT_SYMBOL(g2d_driver_capabilities);
EXPORT_SYMBOL(g2d_register_image_capture);
EXPORT_SYMBOL(g2d_capture_image);
EXPORT_SYMBOL(g2d_readback_image);
EXPORT_SYMBOL(g2d_readback_image_checked);
EXPORT_SYMBOL(g2d_readback_image_region);
EXPORT_SYMBOL(gfx_captured_image_acquire);
EXPORT_SYMBOL(gfx_captured_image_acquire_fd);
EXPORT_SYMBOL(gfx_captured_image_retain);
EXPORT_SYMBOL(gfx_captured_image_release);
EXPORT_SYMBOL(gfx_captured_image_surface);
EXPORT_SYMBOL(gfx_captured_image_from_surface);
EXPORT_SYMBOL(gfx_captured_image_can_recycle);
EXPORT_SYMBOL(gfx_retained_image_from_surface);
EXPORT_SYMBOL(gfx_retained_image_retain);
EXPORT_SYMBOL(gfx_retained_image_release);
EXPORT_SYMBOL(gfx_retained_image_surface);
EXPORT_SYMBOL(gfx_retained_image_can_recycle);
