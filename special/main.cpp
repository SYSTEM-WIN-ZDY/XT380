#include <net/xnet_provider.h>
#include <wsod_product.h>
#include <serial_log.h>
#include <input_method.h>
#include "../OpenXJ380/kernel/build_settings.h"
#include "../kernel/build_config.h"
#include "../OpenXJ380/kernel/boot_debug_color.h"
#include <ahci/ahci.h>
#include <apic/pvclock.h>
#include <block_source.h>
#include <usb_boot_diagnostics.h>
#include <cpu/regio.h>
#include <cpu/idle.h>
#include <device.h>
#include <cpu/fsgsbase.h>
#include <console.h>
#include <dlinker.h>
#include <efi/boot.h>
#include <efi/boot_gop_probe.h>
#include <efi/boot_serial_log.h>
#include <efi/efi.h>
#include <efi/fbc.h>
#include <fs/fatfs/fatfs.h>
#include <fs/ext4/ext4.h>
#include <fs/ntfs/ntfs.h>
#include <fs/iso9660/iso9660.h>
#include <fs/partition.h>
#include <fs/vfs/devfs.h>
#include <fs/vfs/vfs.h>
#include <graphics/GOP.hpp>
#include <graphics/sheet.h>
#include <graphics/gpu_platform.h>
#include <font.h>
#include <hda/hda.h>
#include <hda/pcspk.h>
#include <krlibc.h>
#include <mm/alloc/alloc.h>
#include <mm/frame.h>
#include <nvme/nvme.h>
#include <openxj380/socket.h>
#include <openxj380/syscall.h>
#include <pci/pci.h>
#include <rng.h>
#include <pipe.h>
#include <power.h>
#include <acpi/runtime.h>
#include <proto.hpp>
#include <pty.h>
#include <ps2/keyboard.h>
#include <ps2/mouse.h>
#include <rtc.h>
#include <serial_overlay.h>
#include <sb16.h>
#include <audio_backend.h>
#include <syscall/signal.h>
#include <syscall/syscall.h>
#include <task/pcb.h>
#include <task/scheduler.h>
#include <user/runfile.h>
#include <user/settings.h>
#include <user/info_register.h>
#include <hda/vsound.h>
#include <hda/hda.h>
#include <installer_mode.h>
#include <installer/jobs.h>
#include <installer/context.h>
#include <errno.h>
#include <clipboard.h>
#include <audio.h>
#include <boot_poll.h>
#include "boot_splash.h"

const FrameBufferConfig *fbc_addr;
static int g_boot_xhci_status = -EOPNOTSUPP;

extern volatile int  scheduler_is_ready;
extern XSK_SMP_INFO *xsi;
#define NULL 0
uint64_t *saved_mtrrs;
void     *temp_stack[MAX_CPU_NUM];
bool      no_interrupt = false;

static OpenXJ380MouseInterruptHook g_openxj380_mouse_hook = NULL;
static OpenXJ380KeyboardInterruptHook g_openxj380_keyboard_hook = NULL;
static OpenXJ380SyscallHook g_openxj380_syscall_hook = NULL;
static OpenXJ380ProcessExitHook g_openxj380_process_exit_hook = NULL;
static OpenXJ380ProcessImageHook g_openxj380_process_image_hook = NULL;
extern EFI_SYSTEM_TABLE *EFI_ST;
extern BOOT_CONFIG *EFI_BC;

extern "C" int OpenXJ380Socket_RegisterMouseHook(OpenXJ380MouseInterruptHook hook)
{
    if (hook == NULL) return -1;
    OpenXJ380MouseInterruptHook expected = NULL;
    return __atomic_compare_exchange_n(&g_openxj380_mouse_hook, &expected, hook, false, __ATOMIC_RELEASE,
                                       __ATOMIC_RELAXED)
               ? 0
               : -1;
}

extern "C" int OpenXJ380Socket_RegisterKeyboardHook(OpenXJ380KeyboardInterruptHook hook)
{
    if (hook == NULL) return -1;
    OpenXJ380KeyboardInterruptHook expected = NULL;
    return __atomic_compare_exchange_n(&g_openxj380_keyboard_hook, &expected, hook, false, __ATOMIC_RELEASE,
                                       __ATOMIC_RELAXED)
               ? 0
               : -1;
}

extern "C" void OpenXJ380Socket_UnregisterMouseHook(OpenXJ380MouseInterruptHook hook)
{
    OpenXJ380MouseInterruptHook expected = hook;
    __atomic_compare_exchange_n(&g_openxj380_mouse_hook, &expected, NULL, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

extern "C" void OpenXJ380Socket_UnregisterKeyboardHook(OpenXJ380KeyboardInterruptHook hook)
{
    OpenXJ380KeyboardInterruptHook expected = hook;
    __atomic_compare_exchange_n(&g_openxj380_keyboard_hook, &expected, NULL, false, __ATOMIC_RELEASE,
                                __ATOMIC_RELAXED);
}

extern "C" bool OpenXJ380Socket_MouseInterrupte(const OpenXJ380MouseInterruptInfo *event)
{
    OpenXJ380MouseInterruptHook hook = __atomic_load_n(&g_openxj380_mouse_hook, __ATOMIC_ACQUIRE);
    return hook != NULL && event != NULL && hook(event);
}

extern "C" bool OpenXJ380Socket_KeyboardInterrupt(const OpenXJ380KeyboardInterruptInfo *event)
{
    OpenXJ380KeyboardInterruptHook hook = __atomic_load_n(&g_openxj380_keyboard_hook, __ATOMIC_ACQUIRE);
    return hook != NULL && event != NULL && hook(event);
}

extern "C" const void *OpenXJ380Socket_FramebufferConfig()
{
    return fbc_addr;
}

extern "C" uint64_t OpenXJ380Socket_PowerAction(uint64_t action)
{
    if (EFI_ST == NULL || EFI_BC == NULL) return (uint64_t)-1;
    if (action == XPOWER_REBOOT) power_reboot(EFI_ST, EFI_BC);
    if (action == XPOWER_SHUTDOWN) power_shutdown(EFI_ST, EFI_BC);
    return (uint64_t)-1;
}

extern "C" int OpenXJ380Socket_RegisterSyscallHook(OpenXJ380SyscallHook hook)
{
    if (hook == NULL) return -1;
    OpenXJ380SyscallHook expected = NULL;
    return __atomic_compare_exchange_n(&g_openxj380_syscall_hook, &expected, hook, false, __ATOMIC_RELEASE,
                                       __ATOMIC_RELAXED)
               ? 0
               : -1;
}

extern "C" void OpenXJ380Socket_UnregisterSyscallHook(OpenXJ380SyscallHook hook)
{
    OpenXJ380SyscallHook expected = hook;
    __atomic_compare_exchange_n(&g_openxj380_syscall_hook, &expected, NULL, false, __ATOMIC_RELEASE,
                                __ATOMIC_RELAXED);
}

extern "C" bool OpenXJ380Socket_DispatchSyscall(uint64_t syscall_number, struct X64_REGS *regs)
{
    OpenXJ380SyscallHook hook = __atomic_load_n(&g_openxj380_syscall_hook, __ATOMIC_ACQUIRE);
    return hook != NULL && regs != NULL && hook(syscall_number, regs);
}

extern "C" int OpenXJ380Socket_RegisterProcessExitHook(OpenXJ380ProcessExitHook hook)
{
    if (hook == NULL) return -1;
    OpenXJ380ProcessExitHook expected = NULL;
    return __atomic_compare_exchange_n(&g_openxj380_process_exit_hook, &expected, hook, false, __ATOMIC_RELEASE,
                                       __ATOMIC_RELAXED)
               ? 0
               : -1;
}

extern "C" void OpenXJ380Socket_UnregisterProcessExitHook(OpenXJ380ProcessExitHook hook)
{
    OpenXJ380ProcessExitHook expected = hook;
    __atomic_compare_exchange_n(&g_openxj380_process_exit_hook, &expected, NULL, false, __ATOMIC_RELEASE,
                                __ATOMIC_RELAXED);
}

extern "C" void OpenXJ380Socket_NotifyProcessExit(void *process)
{
    if (process != NULL) clipboard_process_exit((pcb_t)process);
    if (process != NULL) audio_process_exit((pcb_t)process);
    OpenXJ380ProcessExitHook hook = __atomic_load_n(&g_openxj380_process_exit_hook, __ATOMIC_ACQUIRE);
    if (hook != NULL && process != NULL) hook(process);
}

extern "C" int OpenXJ380Socket_RegisterProcessImageHook(OpenXJ380ProcessImageHook hook)
{
    if (hook == NULL) return -EINVAL;
    OpenXJ380ProcessImageHook expected = NULL;
    return __atomic_compare_exchange_n(&g_openxj380_process_image_hook, &expected, hook, false, __ATOMIC_RELEASE,
                                       __ATOMIC_RELAXED) ? 0 : -EBUSY;
}

extern "C" void OpenXJ380Socket_UnregisterProcessImageHook(OpenXJ380ProcessImageHook hook)
{
    OpenXJ380ProcessImageHook expected = hook;
    __atomic_compare_exchange_n(&g_openxj380_process_image_hook, &expected, NULL, false, __ATOMIC_RELEASE,
                                __ATOMIC_RELAXED);
}

extern "C" int OpenXJ380Socket_NotifyProcessImage(uint32_t operation, void *process, void *other)
{
    OpenXJ380ProcessImageHook hook = __atomic_load_n(&g_openxj380_process_image_hook, __ATOMIC_ACQUIRE);
    return hook && process ? hook(operation, process, other) : 0;
}

EXPORT_SYMBOL(OpenXJ380Socket_RegisterProcessImageHook);
EXPORT_SYMBOL(OpenXJ380Socket_UnregisterProcessImageHook);

EXPORT_SYMBOL(OpenXJ380Socket_RegisterMouseHook);
EXPORT_SYMBOL(OpenXJ380Socket_RegisterKeyboardHook);
EXPORT_SYMBOL(OpenXJ380Socket_MouseInterrupte);
EXPORT_SYMBOL(OpenXJ380Socket_KeyboardInterrupt);
EXPORT_SYMBOL(OpenXJ380Socket_UnregisterMouseHook);
EXPORT_SYMBOL(OpenXJ380Socket_UnregisterKeyboardHook);
EXPORT_SYMBOL(OpenXJ380Socket_FramebufferConfig);
EXPORT_SYMBOL(OpenXJ380Socket_PowerAction);
EXPORT_SYMBOL(OpenXJ380Socket_RegisterSyscallHook);
EXPORT_SYMBOL(OpenXJ380Socket_UnregisterSyscallHook);
EXPORT_SYMBOL(OpenXJ380Socket_RegisterProcessExitHook);
EXPORT_SYMBOL(OpenXJ380Socket_UnregisterProcessExitHook);
EXPORT_SYMBOL(OpenXJ380Socket_NotifyProcessExit);

extern bool allow_to_flush;
extern void ahci_set_accel(bool enabled);
extern bool ahci_is_qemu_environment();
extern BOOT_CONFIG *EFI_BC;

extern UserInfo *current_user;

static char busybox_alias_applets[][16] = {
    "[",       "[[",      "ash",      "awk",      "basename", "cat",      "chmod",   "chgrp",
    "chown",   "clear",   "cmp",      "cp",       "cut",      "date",     "dd",      "df",
    "dirname", "dmesg",   "du",       "echo",     "egrep",    "env",      "false",   "fgrep",
    "find",    "free",    "grep",     "gunzip",   "gzip",     "head",     "hexdump", "hostname",
    "id",      "ifconfig","install",  "ip",       "kill",     "killall",  "less",    "ln",
    "ls",
    "mkdir",   "more",    "mount",    "mv",       "nc",       "netstat",  "nslookup","od",
    "pgrep",   "pidof",   "ping",     "pkill",    "printenv", "printf",   "ps",      "pwd",
    "readlink","realpath","reset",    "rm",       "rmdir",    "route",    "sed",     "sh",
    "sleep",   "sort",    "stat",     "stty",     "sync",     "tail",     "tar",     "test",
    "top",     "touch",   "tr",       "true",     "tty",      "umount",   "uname",   "uniq",
    "unzip",   "uptime",  "usleep",   "vi",       "wc",       "which",   "whoami",
    "xargs",   "xxd",     "zcat",     NULL,
};//暴力枚举这一块，好像只能这么做了
  //Maybe we can try to load this applet when vfs inited.

static void load_busybox_alias_applets()
{
    if (current_user == NULL) return;

    char setfile_path[256];
    memset(setfile_path, 0, 256);
    strcat(setfile_path, "/etc/busybox/alias/applets.dat");
    vfs_node_t vfp = vfs_open(setfile_path);
    if (!vfp) return;
    char tmp[1024];
    if (vfp->size >= sizeof(tmp))
    {
        vfs_close(vfp);
        return;
    }
    vfs_read(vfp, tmp, 0, vfp->size);
    char alias[8];
    memset(alias, 0, 8);
    int applet_index = 0, alias_index = 0;
    const int applet_count = sizeof(busybox_alias_applets) / sizeof(busybox_alias_applets[0]);
    for (uint64_t i = 0; i < vfp->size && applet_index < applet_count - 1; i++)
    {
        if (tmp[i] == ',')
        {
            strcpy(busybox_alias_applets[applet_index], alias);
            applet_index++;
            alias_index = 0;
            memset(alias, 0, sizeof(alias));
            continue;
        }
        if (alias_index < sizeof(alias) - 1) alias[alias_index++] = tmp[i];
    }
    if (alias_index > 0 && applet_index < applet_count - 1) strcpy(busybox_alias_applets[applet_index], alias);

    vfs_close(vfp);
}

static const char *busybox_binary_path = "/apps/busybox/busybox";

static void setup_xbps_vfs_aliases()
{
    static const char *xbps_void_key_alias =
        "/var/db/xbps/keys/60:ae:0c:d6:f0:95:17:80:bc:93:46:7a:89:af:a3:2d.plist";
    static const char *xbps_void_key_target =
        "/var/db/xbps/keys/60_ae_0c_d6_f0_95_17_80_bc_93_46_7a_89_af_a3_2d.plist";

    if (vfs_register_alias(xbps_void_key_alias, xbps_void_key_target) == EOK)
    {
        write_serial_fmt("[xbps-debug] key alias %s -> %s\n", xbps_void_key_alias, xbps_void_key_target);
    }
}

static void setup_busybox_vfs_aliases()
{
    const char *prefixes[] = {"/apps", "/bin", NULL};
    for (int p = 0; prefixes[p] != NULL; p++)
    {
        for (int i = 0; busybox_alias_applets[i][0] != '\0'; i++)
        {
            char alias_path[128];
            snprintf(alias_path, sizeof(alias_path), "%s/%s", prefixes[p], busybox_alias_applets[i]);
            if (vfs_register_alias(alias_path, busybox_binary_path) == EOK)
            {
                write_serial_fmt("[busybox-debug] busybox alias %s -> %s\n", alias_path, busybox_binary_path);
            }
        }
    }
}

void init_cpu()
{
    __asm__ __volatile__("movq %%cr0, %%rax\n\t"
                         "and $0xFFF3, %%ax	\n\t" // clear coprocessor emulation CR0.EM and CR0.TS
                         "or $0x2, %%ax\n\t"      // set coprocessor monitoring  CR0.MP
                         "movq %%rax, %%cr0\n\t"
                         "movq %%cr4, %%rax\n\t"
                         "or $(3 << 9), %%ax\n\t" // set CR4.OSFXSR and CR4.OSXMMEXCPT at the same time
                         "movq %%rax, %%cr4\n\t" ::
                             : "rax");

    uint32_t eax = 0;
    uint32_t ebx = 0;
    uint32_t ecx = 0;
    uint32_t edx = 0;
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    if (ecx & (1U << 26))
    {
        uint64_t cr4 = 0;
        __asm__ __volatile__("movq %%cr4, %0" : "=r"(cr4));
        cr4 |= (1ULL << 18); // CR4.OSXSAVE: allow xgetbv/xsetbv/xsave in user-visible CPU feature paths.
        __asm__ __volatile__("movq %0, %%cr4" ::"r"(cr4) : "memory");

        uint32_t xcr0_lo = 0x3; // x87 + SSE only; context switching still uses fxsave/fxrstor.
        uint32_t xcr0_hi = 0;
        __asm__ __volatile__("xsetbv" ::"c"(0), "a"(xcr0_lo), "d"(xcr0_hi) : "memory");
    }

    if (has_fsgsbase())
    {
        uint64_t cr4 = 0;
        __asm__ __volatile__("movq %%cr4, %0" : "=r"(cr4));
        cr4 |= (1ULL << 16);
        __asm__ __volatile__("movq %0, %%cr4" ::"r"(cr4) : "memory");
        read_fsbase  = rdfsbase;
        write_fsbase = wrfsbase;
        read_gsbase  = rdgsbase;
        write_gsbase = wrgsbase;
    }
}

static constexpr uint64_t KERNEL_HEAP_EXTEND_CHUNK = 64UL * 1024UL * 1024UL;
static constexpr uint64_t KERNEL_HEAP_MAX_BYTES    = 2048UL * 1024UL * 1024UL;

static uint64_t kernel_heap_mapped_bytes = 0;
static spin_t   kernel_heap_extend_lock  = SPIN_INIT;
static bool     kernel_heap_initialized  = false;

static uint64_t align_up_u64(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

void init_heap()
{
    page_map_range_to_random(get_kernel_pagedir(), KERNEL_HEAP_BASE, KERNEL_HEAP_BYTES, KERNEL_PTE_FLAGS);
    memset((void *)KERNEL_HEAP_BASE, 0, KERNEL_HEAP_BYTES);
    heap_init((uint8_t *)KERNEL_HEAP_BASE, KERNEL_HEAP_BYTES);
    kernel_heap_mapped_bytes = KERNEL_HEAP_BYTES;
    kernel_heap_initialized  = true;
}

bool kernel_heap_ready()
{
    return kernel_heap_initialized;
}

bool kernel_heap_extend(size_t min_bytes)
{
    if (!kernel_heap_initialized) return false;

    uint64_t extend_bytes = align_up_u64((uint64_t)min_bytes, PAGE_SIZE);
    if (extend_bytes < KERNEL_HEAP_EXTEND_CHUNK) extend_bytes = KERNEL_HEAP_EXTEND_CHUNK;

    spin_lock(&kernel_heap_extend_lock);

    if (kernel_heap_mapped_bytes + extend_bytes > KERNEL_HEAP_MAX_BYTES)
    {
        spin_unlock(&kernel_heap_extend_lock);
        write_serial_string("Kernel heap extend refused: limit reached.\n");
        return false;
    }

    uint64_t extend_base = KERNEL_HEAP_BASE + kernel_heap_mapped_bytes;
    uint64_t mapped      = 0;
    for (; mapped < extend_bytes; mapped += PAGE_SIZE)
    {
        uint64_t frame = alloc_frames(1);
        if (frame == 0)
        {
            unmap_page_range(get_kernel_pagedir(), extend_base, mapped);
            spin_unlock(&kernel_heap_extend_lock);
            write_serial_string("Kernel heap extend failed: cannot allocate frames.\n");
            return false;
        }
        memset(phys_to_virt(frame), 0, PAGE_SIZE);
        page_map_to(get_kernel_pagedir(), extend_base + mapped, frame, KERNEL_PTE_FLAGS | PTE_FRAME_ALLOCATED);
    }
    memset((void *)extend_base, 0, extend_bytes);

    bool ok = heap_extend((uint8_t *)extend_base, extend_bytes);
    if (ok)
    {
        kernel_heap_mapped_bytes += extend_bytes;
        write_serial_string("Kernel heap extended by ");
        write_serial_dec(extend_bytes / 1024 / 1024);
        write_serial_string(" MiB, total ");
        write_serial_dec(kernel_heap_mapped_bytes / 1024 / 1024);
        write_serial_string(" MiB.\n");
    }
    else
    {
        unmap_page_range(get_kernel_pagedir(), extend_base, extend_bytes);
        write_serial_string("Kernel heap extend failed.\n");
    }

    spin_unlock(&kernel_heap_extend_lock);
    return ok;
}

extern void     nvme_setup();
#if CONFIG_KERNEL_BUILTIN_XHCI
extern int      xhci_setup();
extern void     xhci_start_workers();
#endif
extern void     mount_root();
extern void     stdio_init();
extern void     init_xapi_memory_size(const EFI_SYSTEM_TABLE &, const MEMORY_MAP &);
extern int      socketfs_setup();
extern void     procfs_setup();
extern int      dnsfs_setup();
extern int      nmfs_setup();
extern int      tmpfs_setup();
EFI_SYSTEM_TABLE *EFI_ST;
BOOT_CONFIG *EFI_BC;
static BOOT_CONFIG g_kernel_boot_config;

extern const uint8_t _binary___graphics_logo_xj380_2_png_start;
extern const uint8_t _binary___graphics_logo_xj380_2_png_end;
extern const uint8_t _binary___font_hankaku_bin_start;
extern "C" unsigned char *stbi_load_from_memory(const unsigned char *buffer, int len, int *x, int *y,
                                                 int *channels_in_file, int desired_channels);
extern "C" void           stbi_image_free(void *retval_from_stbi_load);
extern "C" int            stbir_resize_uint8(const unsigned char *input_pixels, int input_w, int input_h,
                                             int input_stride_in_bytes, unsigned char *output_pixels, int output_w,
                                             int output_h, int output_stride_in_bytes, int num_channels);

static BootSplash g_boot_splash;

static void poll_boot_progress_animation(uint64_t now_ns)
{
    g_boot_splash.poll(now_ns);
}

static void start_boot_progress_animation(const FrameBufferConfig &fbc, int text_y)
{
    if (g_boot_splash.start(fbc, text_y, &_binary___font_hankaku_bin_start, nanoTime()))
        __atomic_store_n(&boot_poll_hook, poll_boot_progress_animation, __ATOMIC_RELEASE);
}

static void stop_boot_progress_animation()
{
    __atomic_store_n(&boot_poll_hook, nullptr, __ATOMIC_RELEASE);
    g_boot_splash.stop();
}

static void draw_boot_progress_logo(const FrameBufferConfig &fbc)
{
    // 早期启动阶段（KernelMain 进度条）显示真实 XJ380 Logo
    const int debug_top = (int)boot_debug::reserved_height(fbc);
    rect(fbc, 0, debug_top, (int)fbc.horizontal_resolution, (int)fbc.vertical_resolution, {0x0d, 0x13, 0x24});
    int text_y = ((int)fbc.vertical_resolution - 16) / 2;
    if (text_y < debug_top) text_y = debug_top;

    const unsigned char *png      = (const unsigned char *)&_binary___graphics_logo_xj380_2_png_start;
    const unsigned char *png_end  = (const unsigned char *)&_binary___graphics_logo_xj380_2_png_end;
    size_t               png_bytes = (size_t)(png_end - png);
    if (png_bytes == 0) {
        WriteString(fbc, ((int)fbc.horizontal_resolution - 40) / 2, text_y, "XJ380", {0xff, 0xff, 0xff});
        start_boot_progress_animation(fbc, text_y + 30);
        return;
    }

    int src_w = 0, src_h = 0, src_c = 0;
    unsigned char *src_rgba = stbi_load_from_memory(png, (int)png_bytes, &src_w, &src_h, &src_c, 4);
    if (src_rgba == NULL || src_w <= 0 || src_h <= 0) {
        if (src_rgba) stbi_image_free(src_rgba);
        WriteString(fbc, ((int)fbc.horizontal_resolution - 40) / 2, text_y, "XJ380", {0xff, 0xff, 0xff});
        start_boot_progress_animation(fbc, text_y + 30);
        return;
    }

    int logo_w = (int)(fbc.horizontal_resolution * 0.30f);
    if (logo_w < 180) logo_w = 180;
    if (logo_w > 520) logo_w = 520;
    int logo_h = (int)(((int64_t)logo_w * src_h) / src_w);

    int logo_x = ((int)fbc.horizontal_resolution - logo_w) / 2;
    int logo_y = ((int)fbc.vertical_resolution - logo_h) / 2 - 8;
    if (logo_y < 16) logo_y = 16;
    if (logo_y < debug_top) logo_y = debug_top;

    unsigned char *blit_rgba = src_rgba;
    if (logo_w != src_w || logo_h != src_h) {
        unsigned char *scaled = (unsigned char *)malloc((size_t)logo_w * logo_h * 4);
        if (scaled != NULL &&
            stbir_resize_uint8(src_rgba, src_w, src_h, 0, scaled, logo_w, logo_h, 0, 4) != 0) {
            blit_rgba = scaled;
        } else if (scaled != NULL) {
            free(scaled);
            logo_w = src_w;
            logo_h = src_h;
            logo_x = ((int)fbc.horizontal_resolution - logo_w) / 2;
            logo_y = ((int)fbc.vertical_resolution - logo_h) / 2 - 8;
            if (logo_y < 16) logo_y = 16;
            if (logo_y < debug_top) logo_y = debug_top;
        }
    }

    for (int y = 0; y < logo_h; ++y)
    {
        int dst_y = logo_y + y;
        if (dst_y < debug_top || dst_y >= (int)fbc.vertical_resolution) continue;
        for (int x = 0; x < logo_w; ++x)
        {
            int dst_x = logo_x + x;
            if (dst_x < 0 || dst_x >= (int)fbc.horizontal_resolution) continue;

            const uint8_t *src = &blit_rgba[(y * logo_w + x) * 4];
            uint8_t        sa  = src[3];
            if (sa == 0) continue;

            uint8_t *dst = PixelAt(dst_x, dst_y, fbc);
            uint8_t  dr, dg, db;
            if (fbc.pixel_format == PixelFormat::kRGBR) {
                dr = dst[0];
                dg = dst[1];
                db = dst[2];
            } else {
                db = dst[0];
                dg = dst[1];
                dr = dst[2];
            }

            uint8_t nr = (uint8_t)(((uint16_t)src[0] * sa + (uint16_t)dr * (255 - sa)) / 255);
            uint8_t ng = (uint8_t)(((uint16_t)src[1] * sa + (uint16_t)dg * (255 - sa)) / 255);
            uint8_t nb = (uint8_t)(((uint16_t)src[2] * sa + (uint16_t)db * (255 - sa)) / 255);

            if (fbc.pixel_format == PixelFormat::kRGBR) {
                dst[0] = nr;
                dst[1] = ng;
                dst[2] = nb;
            } else {
                dst[0] = nb;
                dst[1] = ng;
                dst[2] = nr;
            }
        }
    }

    if (blit_rgba != src_rgba) free(blit_rgba);
    stbi_image_free(src_rgba);

    start_boot_progress_animation(fbc, logo_y + logo_h + 14);
}

static void installer_boot_require(int result, const char *phase)
{
    if (result >= 0) return;
    stop_boot_progress_animation();
    write_serial_fmt("installer: %s failed=%d; no system-root fallback\n", phase, result);
    BlockSourceUsbDiagnostics usb = {};
    bool have_usb = EFI_BC && (EFI_BC->boot_flags & BOOT_FLAG_INSTALLER_HANDOFF) &&
                    block_source_usb_diagnostics(EFI_BC->installer_handoff.source, &usb);
    if (have_usb)
        write_serial_fmt_heapless("installer: USB source xhci=%d registered=%u pci_match=%u path_match=%u "
                                  "disconnected=%u expected=%u/%u/%u observed=%u/%u/%u\n",
                                  g_boot_xhci_status, usb.registrations, usb.controller_matches, usb.topology_matches,
                                  usb.disconnected, unsigned(usb.expected_port), unsigned(usb.expected_interface),
                                  unsigned(usb.expected_depth), unsigned(usb.observed_port),
                                  unsigned(usb.observed_interface), unsigned(usb.observed_depth));
    UsbBootDiagnostics trace = {};
    bool have_trace = false;
#if CONFIG_KERNEL_BUILTIN_XHCI
    have_trace = xhci_boot_diagnostics(&trace);
#endif
    const auto &probe = trace.expected.port ? trace.expected : trace.last;
    if (have_trace)
        write_serial_fmt_heapless("installer: USB probe port=%u stage=%s rc=%d cc=%u timeout=%u "
                                  "portsc=0x%x cmd=0x%x sts=0x%x connected=%u mask=0x%llx VID=%04x PID=%04x "
                                  "iface=%02x/%02x/%02x req=%x type=%x cdb=%x csw=%x\n",
                                  probe.port, usb_boot_stage_name(probe.first_error ? probe.failed_stage : probe.stage),
                                  probe.first_error ? probe.first_error : probe.result,
                                  probe.completion_code, probe.timed_out, trace.expected_portsc, trace.command, trace.status,
                                  trace.connected,
                                  (unsigned long long)trace.connected_mask, unsigned(probe.vendor), unsigned(probe.product),
                                  unsigned(probe.interface_class), unsigned(probe.interface_subclass),
                                  unsigned(probe.interface_protocol), probe.request, probe.request_type,
                                  probe.opcode, probe.scsi_status);
    // A CLI/HLT safety stop is reported by VMware as a disabled guest CPU.
    // Replace the splash first so the actual failure remains visible. This
    // bootstrap framebuffer path uses the built-in ASCII font, without VFS,
    // allocation or compositor locks; the normal graphics worker is not live.
    if (fbc_addr && fbc_addr->horizontal_resolution >= 640 && fbc_addr->vertical_resolution >= 240)
    {
        int error_top = 80;
        int debug_top = (int)boot_debug::show_failure(*fbc_addr);
        if (error_top < debug_top) error_top = debug_top;
        rect(*fbc_addr, 0, error_top, int(fbc_addr->horizontal_resolution), error_top + 64, {0x74, 0x1b, 0x25});
        WriteString(*fbc_addr, 24, error_top + 20, "Installer startup failed", {0xff, 0xff, 0xff});
        char detail[160];
        sprintf(detail, "Stage: %.80s   error: %d", phase, result);
        WriteString(*fbc_addr, 24, error_top + 52, detail, {0xff, 0xff, 0xff});
        WriteString(*fbc_addr, 24, error_top + 84, "Startup stopped safely. See the serial log for details.",
                    {0xff, 0xff, 0xff});
        if (have_usb && int(fbc_addr->vertical_resolution) >= error_top + 156)
        {
            sprintf(detail, "USB: xhci=%d registered=%u pci-match=%u path-match=%u disconnected=%u",
                    g_boot_xhci_status, usb.registrations, usb.controller_matches, usb.topology_matches,
                    usb.disconnected);
            WriteString(*fbc_addr, 24, error_top + 108, detail, {0xff, 0xe8, 0x90});
            if (usb.controller_matches)
                sprintf(detail, "UEFI root-port/iface/depth=%u/%u/%u; native=%u/%u/%u",
                        unsigned(usb.expected_port), unsigned(usb.expected_interface), unsigned(usb.expected_depth),
                        unsigned(usb.observed_port), unsigned(usb.observed_interface), unsigned(usb.observed_depth));
            else
                sprintf(detail, "UEFI root-port/iface/depth=%u/%u/%u; native boot USB not registered",
                        unsigned(usb.expected_port), unsigned(usb.expected_interface), unsigned(usb.expected_depth));
            WriteString(*fbc_addr, 24, error_top + 132, detail, {0xff, 0xe8, 0x90});
            if (have_trace && int(fbc_addr->vertical_resolution) >= error_top + 228)
            {
                sprintf(detail, "xHCI port=%u PSC=%08x CMD=%x STS=%x n=%u mask=%llx", trace.expected_port,
                        trace.expected_portsc, trace.command, trace.status, trace.connected, (unsigned long long)trace.connected_mask);
                WriteString(*fbc_addr, 24, error_top + 156, detail, {0xff, 0xe8, 0x90});
                sprintf(detail, "Probe port=%u %s rc=%d cc=%u timeout=%u", probe.port,
                        usb_boot_stage_name(probe.first_error ? probe.failed_stage : probe.stage),
                        probe.first_error ? probe.first_error : probe.result,
                        probe.completion_code, probe.timed_out);
                WriteString(*fbc_addr, 24, error_top + 180, detail, {0xff, 0xe8, 0x90});
                sprintf(detail, "VID/PID=%04x/%04x iface=%02x/%02x/%02x cdb=%02x csw=%x req=%02x/%02x",
                        unsigned(probe.vendor), unsigned(probe.product), unsigned(probe.interface_class),
                        unsigned(probe.interface_subclass), unsigned(probe.interface_protocol), probe.opcode,
                        probe.scsi_status, probe.request_type, probe.request);
                WriteString(*fbc_addr, 24, error_top + 204, detail, {0xff, 0xe8, 0x90});
            }
        }
    }
    for (;;) __asm__ volatile("cli; hlt" ::: "memory");
}

static void installer_check_mount(const char *path)
{
    vfs_node_t node = vfs_open(path);
    bool mounted = node && node->is_mount && node->fsid != rootdir->fsid;
    if (node) vfs_close(node);
    installer_boot_require(mounted ? 0 : -ENODEV, path);
}

static int launch_native_installer()
{
    int result = installer::session_activate_native();
    if (result >= 0) result = installer_launch_app_checked();
    if (result < 0) installer::session_revoke_native();
    write_serial_fmt("installer: native user launch result=%d\n", result);
    return result;
}

static int start_installer_graphics()
{
    dlinker_init();
    void *module = dlopen("/system/mod/graphics.sys", RTLD_NOW | RTLD_KERNEL | RTLD_NODELETE);
    if (!module) return -ENOEXEC;
    using Start = int (*)(int (*)());
    auto start = reinterpret_cast<Start>(dlsym(module, "xj380_graphics_start_installer"));
    // Keep a failed/partially initialized module pinned; never reuse its state.
    return start ? start(launch_native_installer) : -ENOEXEC;
}

static XJ_GOP_PROBE g_gop_probe;

static void log_gop_probe_state(const char *stage, const XJ_GOP_PROBE_STATE &state)
{
    write_serial_fmt("GOP_PROBE state=%s mode=%u size=%ux%u stride=%u format=%u fb=%llx bytes=%llu\n",
                     stage, state.index, state.width, state.height, state.stride, state.format,
                     state.framebuffer, state.bytes);
}

static void log_gop_probe_edids(const char *kind, const XJ_GOP_PROBE_EDID_LIST &list)
{
    write_serial_fmt("GOP_PROBE edid=%s status=%llx handles=%llu captured=%u\n",
                     kind, list.status, list.handles, list.captured);
    for (uint32_t i = 0; i < list.captured && i < XJ_GOP_PROBE_EDIDS; ++i)
    {
        const auto &edid = list.edids[i];
        write_serial_fmt("GOP_PROBE edid=%s handle=%u selected_gop=%u bytes=%u captured=%u\n",
                         kind, edid.handle, edid.selected_gop, edid.bytes, edid.captured);
        constexpr char hex[] = "0123456789abcdef";
        for (uint32_t offset = 0; offset < edid.captured && offset < sizeof(edid.data);)
        {
            const uint32_t first = offset;
            char row[65];
            uint32_t chars = 0;
            while (chars < sizeof(row) - 1 && offset < edid.captured && offset < sizeof(edid.data))
            {
                const uint32_t byte = edid.data[offset++];
                row[chars++] = hex[byte >> 4];
                row[chars++] = hex[byte & 15];
            }
            row[chars] = '\0';
            write_serial_fmt("GOP_PROBE edid=%s handle=%u offset=%u hex=%s\n", kind, edid.handle, first, row);
        }
    }
}

static void log_gop_probe(const XJ_GOP_PROBE &probe)
{
    write_serial_fmt("GOP_PROBE version=%u\n", probe.version);
    if (probe.version != XJ_GOP_PROBE_VERSION) return;
    log_gop_probe_state("entry", probe.entry);
    log_gop_probe_state("before-set", probe.before_set);
    log_gop_probe_state("handoff", probe.handoff);
    write_serial_fmt("GOP_PROBE modes=%u captured=%u request=%ux%u set_attempts=%u last_index=%u last_status=%llx\n",
                     probe.max_modes, probe.captured_modes, probe.requested_width, probe.requested_height,
                     probe.set_attempts, probe.last_set_index, probe.last_set_status);
    for (uint32_t i = 0; i < probe.captured_modes && i < XJ_GOP_PROBE_MODES; ++i)
    {
        const auto &mode = probe.modes[i];
        write_serial_fmt("GOP_PROBE candidate=%u size=%ux%u stride=%u format=%u query=%llx set=%u status=%llx\n",
                         i, mode.width, mode.height, mode.stride, mode.format, mode.query_status,
                         mode.set_attempted, mode.set_status);
    }
    log_gop_probe_edids("active", probe.active);
    log_gop_probe_edids("discovered", probe.discovered);
}

extern "C" void KernelMain(const FrameBufferConfig &fbc, EFI_SYSTEM_TABLE &SystemTable, const void *BootConfigIn)
{
    init_serial();
    using BootStep = boot_debug::Step;
    boot_debug::initialize(fbc);
    boot_debug::begin(fbc, BootStep::BootConfig);
    // Old bootloaders provide only the legacy prefix, with no extension tail.
    memset(&g_kernel_boot_config, 0, sizeof(g_kernel_boot_config));
    memcpy(&g_kernel_boot_config, BootConfigIn, BOOT_CONFIG_LEGACY_BYTES);
    if ((g_kernel_boot_config.boot_flags & BOOT_FLAG_BOUND_ROOT) != 0)
        memcpy(&g_kernel_boot_config.root_binding, (const unsigned char *)BootConfigIn + BOOT_CONFIG_LEGACY_BYTES,
               sizeof(XJ_ROOT_BINDING));
    if ((g_kernel_boot_config.boot_flags & BOOT_FLAG_INSTALLER_HANDOFF) != 0)
        memcpy(&g_kernel_boot_config.installer_handoff,
               (const unsigned char *)BootConfigIn + __builtin_offsetof(BOOT_CONFIG, installer_handoff),
               sizeof(XJ_INSTALLER_HANDOFF));
    if ((g_kernel_boot_config.boot_flags & BOOT_FLAG_ACPI_ROOT) != 0)
        memcpy(&g_kernel_boot_config.acpi_rsdp,
               (const unsigned char *)BootConfigIn + __builtin_offsetof(BOOT_CONFIG, acpi_rsdp),
               sizeof(g_kernel_boot_config.acpi_rsdp));
    if ((g_kernel_boot_config.boot_flags & BOOT_FLAG_GOP_PROBE) != 0)
        memcpy(&g_gop_probe, (const unsigned char *)BootConfigIn + XJ_GOP_PROBE_OFFSET(BOOT_CONFIG),
               sizeof(g_gop_probe));
    if (g_kernel_boot_config.boot_flags & BOOT_FLAG_SERIAL_LOG)
    {
        const size_t offset = XJ_BOOT_SERIAL_LOG_OFFSET(BOOT_CONFIG, g_kernel_boot_config.boot_flags);
        const auto *log = reinterpret_cast<const XJ_BOOT_SERIAL_LOG *>((const unsigned char *)BootConfigIn + offset);
        if (log->length <= sizeof(log->bytes))
        {
            serial_log_append(log->bytes, log->length);
            serial_crash_record(log->bytes, log->length);
        }
    }
    BOOT_CONFIG &BootConfig = g_kernel_boot_config;
    boot_debug::returned(fbc, BootStep::BootConfig);

    boot_debug::begin(fbc, BootStep::Console);
    fbc_addr = &fbc;
    console_init(fbc);
    serial_overlay_init(fbc);
    no_interrupt = true;
    disable_intr();
    EFI_ST = &SystemTable;
    EFI_BC = &BootConfig;
    boot_debug::returned(fbc, BootStep::Console);

    const int boot_progress_y = (int)boot_debug::reserved_height(fbc);

    // 开机进度条
    rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution),
         boot_progress_y + 7, {0xe6, 0xe6, 0xe6});

    boot_debug::begin(fbc, BootStep::Cpu);
    init_cpu();
    boot_debug::returned(fbc, BootStep::Cpu);
    boot_debug::begin(fbc, BootStep::Idt);
    init_idt();
    boot_debug::returned(fbc, BootStep::Idt);
    boot_debug::begin(fbc, BootStep::Gdt);
    init_gdt();
    boot_debug::returned(fbc, BootStep::Gdt);
    boot_debug::begin(fbc, BootStep::Hpet);
    init_hpet(BootConfig.HPET);
    boot_debug::returned(fbc, BootStep::Hpet);
    boot_debug::begin(fbc, BootStep::Apic);
    init_apic(BootConfig.MADT);
    boot_debug::returned(fbc, BootStep::Apic);

    // CPU 初始化完成
    rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution) / 10 * 1,
         boot_progress_y + 7, {0x00, 0xa2, 0xe8});

    boot_debug::begin(fbc, BootStep::Hhdm);
    init_hhdm();
    boot_debug::returned(fbc, BootStep::Hhdm);
    boot_debug::begin(fbc, BootStep::InstallerBoot);
    int installer_boot_status = installer::session_boot_prepare(BootConfig, BootConfigIn);
    boot_debug::returned(fbc, BootStep::InstallerBoot);
    if ((BootConfig.boot_flags & BOOT_FLAG_INSTALLER) != 0)
        write_serial_fmt("installer: boot memory proof result=%d\n", installer_boot_status);
    boot_debug::begin(fbc, BootStep::Frames);
    init_frame(BootConfig.MemoryMap);
    init_xapi_memory_size(SystemTable, BootConfig.MemoryMap);
    boot_debug::returned(fbc, BootStep::Frames);
    boot_debug::begin(fbc, BootStep::Heap);
    init_heap();
    boot_debug::returned(fbc, BootStep::Heap);
    boot_debug::begin(fbc, BootStep::BootLogo);
    draw_boot_progress_logo(*fbc_addr);
    boot_debug::returned(fbc, BootStep::BootLogo);
    serial_overlay_redraw();

    // 内存初始化完成
    rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution) / 10 * 3,
         boot_progress_y + 7, {0x00, 0xa2, 0xe8});

    write_serial_string("BOOT: device_manager_init begin\n");
    boot_debug::begin(fbc, BootStep::DeviceManager);
    device_manager_init();
    boot_debug::returned(fbc, BootStep::DeviceManager);
    write_serial_string("BOOT: device_manager_init done\n");
    write_serial_string("BOOT: vfs_init begin\n");
    boot_debug::begin(fbc, BootStep::Vfs);
    vfs_init();
    boot_debug::returned(fbc, BootStep::Vfs);
    write_serial_string("BOOT: vfs_init done\n");
    write_serial_string("BOOT: fatfs_init begin\n");
    boot_debug::begin(fbc, BootStep::FatFs);
    fatfs_init();
    boot_debug::returned(fbc, BootStep::FatFs);
    boot_debug::begin(fbc, BootStep::Ext4Fs);
    ext4fs_init();
    ntfsfs_init();
    iso9660fs_init();
    boot_debug::returned(fbc, BootStep::Ext4Fs);
    write_serial_string("BOOT: fatfs_init done\n");
    write_serial_string("BOOT: devfs_setup begin\n");
    boot_debug::begin(fbc, BootStep::DevFs);
    devfs_setup();
    boot_debug::returned(fbc, BootStep::DevFs);
    write_serial_string("BOOT: devfs_setup done\n");

    write_serial_string("BOOT: pci_setup begin\n");
    boot_debug::begin(fbc, BootStep::PciSetup);
    pci_setup(BootConfig.MCFG);
    boot_debug::returned(fbc, BootStep::PciSetup);
    write_serial_string("BOOT: pci_setup done\n");
    write_serial_string("BOOT: pci_init begin\n");
    boot_debug::begin(fbc, BootStep::PciInit);
    pci_init();
    boot_debug::returned(fbc, BootStep::PciInit);
    boot_debug::begin(fbc, BootStep::Rng);
    rng_init();
    boot_debug::returned(fbc, BootStep::Rng);
    write_serial_string("BOOT: pci_init done\n");
    write_serial_fmt("VM hint: %s\n", BootConfig.is_qemu == 1 ? "QEMU/BOCHS" : "generic/VMware/real hardware");
    if (BootConfig.boot_flags != 0) write_serial_fmt("Boot option flags: 0x%llx\n", BootConfig.boot_flags);
    if ((BootConfig.boot_flags & BOOT_FLAG_GOP_PROBE) != 0) log_gop_probe(g_gop_probe);
    if ((BootConfig.boot_flags & BOOT_FLAG_LAST_KNOWN_GOOD) != 0)
        write_serial_string("BOOT: last known good configuration selected\n");
    ahci_set_environment(BootConfig.is_qemu == 1);
    write_serial_string("BOOT: ahci_setup begin\n");
    boot_debug::begin(fbc, BootStep::Ahci);
    ahci_setup();
    boot_debug::returned(fbc, BootStep::Ahci);
    write_serial_string("BOOT: ahci_setup done\n");
    ahci_set_accel(false);
    write_serial_string("BOOT: nvme_setup begin\n");
    boot_debug::begin(fbc, BootStep::Nvme);
    nvme_setup();
    boot_debug::returned(fbc, BootStep::Nvme);
    write_serial_string("BOOT: nvme_setup done\n");

    extern void ide_setup(void);
    write_serial_string("BOOT: ide_setup begin\n");
    boot_debug::begin(fbc, BootStep::Ide);
    ide_setup();
    boot_debug::returned(fbc, BootStep::Ide);
    write_serial_string("BOOT: ide_setup done\n");
#if CONFIG_KERNEL_BUILTIN_XHCI
    write_serial_string("BOOT: xhci_setup begin\n");
    boot_debug::begin(fbc, BootStep::Xhci);
    g_boot_xhci_status = xhci_setup();
    write_serial_fmt("BOOT: xhci_setup result=%d\n", g_boot_xhci_status);
    boot_debug::returned(fbc, BootStep::Xhci);
    write_serial_string("BOOT: xhci_setup done\n");
#else
    boot_debug::skip(fbc, BootStep::Xhci);
#endif
    write_serial_string("BOOT: partition_init begin\n");
    boot_debug::begin(fbc, BootStep::Partitions);
    partition_init();
    boot_debug::returned(fbc, BootStep::Partitions);
    write_serial_string("BOOT: partition_init done\n");
    // enable_intr();

    // disable_intr();
    // Probe one shared audio output: HDA, ICH AC97, ES1371, then ISA SB16.
    boot_debug::begin(fbc, BootStep::Audio);
    audio_backend_init();
    boot_debug::returned(fbc, BootStep::Audio);

    boot_debug::begin(fbc, BootStep::Keyboard);
    keyboard_init();
    boot_debug::returned(fbc, BootStep::Keyboard);
    boot_debug::begin(fbc, BootStep::Mouse);
    mouse_init();
    boot_debug::returned(fbc, BootStep::Mouse);

    // 驱动初始化完成
    rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution) / 10 * 5,
         boot_progress_y + 7, {0x00, 0xa2, 0xe8});

    disable_intr();

    boot_debug::begin(fbc, BootStep::Processes);
    process_setup();
    boot_debug::returned(fbc, BootStep::Processes);

    boot_debug::begin(fbc, BootStep::SmpParameters);
    // 超绝偷懒解法，等有内存管理且在这之前初始化的时候叫我来改
    saved_mtrrs = (uint64_t *)((uint64_t)BootConfig.saved_mtrrs + 0xffff800000000000);
    for (int i = 0; i < MAX_CPU_NUM; ++i)
        temp_stack[i] = BootConfig.temp_stack[i];
    boot_debug::returned(fbc, BootStep::SmpParameters);

    boot_debug::begin(fbc, BootStep::Smp);
    init_smp(BootConfig.MADT);
    boot_debug::returned(fbc, BootStep::Smp);

    boot_debug::begin(fbc, BootStep::IdleThread);
    const size_t idle_alloc_size = (sizeof(struct thread_control_block) + 15ULL) & ~15ULL;
    tcb_t idle_thread            = (tcb_t)aligned_alloc(16, idle_alloc_size);
    if (idle_thread != NULL) memset(idle_thread, 0, sizeof(struct thread_control_block));
    if (idle_thread == NULL) while (true) { __asm__ volatile("hlt"); }
    idle_thread->task_level   = TASK_IDLE_LEVEL;
    idle_thread->tid          = __atomic_fetch_add(&now_tid, 1, __ATOMIC_SEQ_CST);
    idle_thread->parent_group = kernel_group;
    idle_thread->kernel_stack = get_rsp();
    idle_thread->status       = RUNNING;
    strcpy(idle_thread->name, "idle thread");
    idle_thread->fs           = 0x10;
    idle_thread->fs_base      = 0;
    idle_thread->group_index  = queue_enqueue(kernel_group->thread_queue, idle_thread);
    idle_thread->context0.rsp = get_rsp();
    set_kernel_stack(get_rsp());
    idle_thread->queue_index = queue_enqueue_ref(get_current_cpu()->scheduler_queue, idle_thread, &idle_thread->sched_node);

    idle_thread->str_cwd = "/";
    idle_thread->cwd     = rootdir;
    save_fpu_context(&idle_thread->fpu_context);

    get_current_cpu()->current_task = idle_thread;
    write_kgsbase((uint64_t)get_current_cpu());
    boot_debug::returned(fbc, BootStep::IdleThread);

    boot_debug::begin(fbc, BootStep::LowMappings);
    memset(phys_to_virt(get_cr3()), 0, PAGE_SIZE / 2);
    boot_debug::returned(fbc, BootStep::LowMappings);

#if CONFIG_KERNEL_BUILTIN_XHCI
    boot_debug::begin(fbc, BootStep::XhciWorkers);
    xhci_start_workers();
    boot_debug::returned(fbc, BootStep::XhciWorkers);
#else
    boot_debug::skip(fbc, BootStep::XhciWorkers);
#endif


    // 多任务初始化完成
    rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution) / 20 * 11,
         boot_progress_y + 7, {0x00, 0xa2, 0xe8});

    const char *installer_failure_phase = "boot memory proof";
    bool installer_mode = false;
    if ((BootConfig.boot_flags & BOOT_FLAG_INSTALLER) != 0)
    {
        if (installer_boot_status == 0)
        {
            installer_failure_phase = "package validation";
            boot_debug::begin(fbc, BootStep::InstallerPackages);
            installer_boot_status = installer::session_packages_prepare();
            boot_debug::returned(fbc, BootStep::InstallerPackages);
            write_serial_fmt("installer: complete package validation result=%d\n", installer_boot_status);
            if (installer_boot_status == 0)
            {
                installer_failure_phase = "installation source";
                boot_debug::begin(fbc, BootStep::InstallerSource);
                installer_boot_status = installer::session_source_prepare();
                boot_debug::returned(fbc, BootStep::InstallerSource);
                write_serial_fmt("installer: retained source lifetime result=%d\n", installer_boot_status);
                if (installer_boot_status == 0)
                {
                    installer_failure_phase = "private root creation";
                    boot_debug::begin(fbc, BootStep::InstallerRootPrepare);
                    installer_boot_status = installer::root_prepare_private();
                    boot_debug::returned(fbc, BootStep::InstallerRootPrepare);
                    installer::RootStageSnapshot root_stage = {};
                    installer::root_stage_snapshot(&root_stage);
                    write_serial_fmt("installer: private root result=%d entries=%llu bytes=%llu published=%u\n",
                                     installer_boot_status, root_stage.entries, root_stage.data_bytes,
                                     unsigned(root_stage.published));
                    if (installer_boot_status == 0)
                    {
                        installer_failure_phase = "root publication";
                        boot_debug::begin(fbc, BootStep::InstallerRootPublish);
                        installer_boot_status = installer::root_publish_private();
                        boot_debug::returned(fbc, BootStep::InstallerRootPublish);
                        installer::root_stage_snapshot(&root_stage);
                        write_serial_fmt("installer: root publication result=%d entries=%llu published=%u\n",
                                         installer_boot_status, root_stage.entries, unsigned(root_stage.published));
                    }
                    else
                        boot_debug::skip(fbc, BootStep::InstallerRootPublish);
                }
                else
                    boot_debug::skip(fbc, BootStep::InstallerRootPrepare, BootStep::InstallerRootPublish);
            }
            else
                boot_debug::skip(fbc, BootStep::InstallerSource, BootStep::InstallerRootPublish);
        }
        else
            boot_debug::skip(fbc, BootStep::InstallerPackages, BootStep::InstallerRootPublish);
        boot_debug::begin(fbc, BootStep::InstallerRootCheck);
        installer_boot_require(installer_boot_status, installer_failure_phase);
        boot_debug::returned(fbc, BootStep::InstallerRootCheck);
        installer_mode = true;
    }
    else
        boot_debug::skip(fbc, BootStep::InstallerPackages, BootStep::InstallerRootCheck);
    if (!installer_mode)
    {
        boot_debug::begin(fbc, BootStep::MountRoot);
        mount_root();
        boot_debug::returned(fbc, BootStep::MountRoot);
        if ((BootConfig.boot_flags & BOOT_FLAG_BOUND_ROOT) &&
            xj_root_binding_filesystem(&BootConfig.root_binding) == XJ_ROOT_FILESYSTEM_FAT32)
        {
            // EFI verified these fields against the kernel it loaded. The
            // FAT32 mount has also checked the system copy before returning.
            write_serial_fmt("ROOT: verified FAT32 kernel bytes=%llu crc32c=%08x\n",
                             static_cast<unsigned long long>(xj_root_binding_kernel_bytes(&BootConfig.root_binding)),
                             unsigned(xj_root_binding_kernel_crc32c(&BootConfig.root_binding)));
        }
        iso9660fs_automount();
#if CONFIG_KERNEL_BUSYBOX_ALIASES
        boot_debug::begin(fbc, BootStep::BusyboxAliases);
        setup_busybox_vfs_aliases();
        boot_debug::returned(fbc, BootStep::BusyboxAliases);
#else
        boot_debug::skip(fbc, BootStep::BusyboxAliases);
#endif
        boot_debug::begin(fbc, BootStep::XbpsAliases);
        setup_xbps_vfs_aliases();
        boot_debug::returned(fbc, BootStep::XbpsAliases);
    }
    else
        boot_debug::skip(fbc, BootStep::MountRoot, BootStep::XbpsAliases);
    if (!installer_root_is_tmpfs_ready())
    {
        boot_debug::begin(fbc, BootStep::TmpFs);
        tmpfs_setup();
        boot_debug::returned(fbc, BootStep::TmpFs);
    }
    else
        boot_debug::skip(fbc, BootStep::TmpFs);
    if (installer_mode)
    {
        boot_debug::begin(fbc, BootStep::PipeMountpoint);
        installer_boot_require(installer::root_prepare_mountpoint("/pipe"), "pipe mountpoint");
        boot_debug::returned(fbc, BootStep::PipeMountpoint);
    }
    else
        boot_debug::skip(fbc, BootStep::PipeMountpoint);
    boot_debug::begin(fbc, BootStep::PipeFs);
    pipefs_setup();
    boot_debug::returned(fbc, BootStep::PipeFs);
    if (installer_mode)
    {
        boot_debug::begin(fbc, BootStep::PipeCheck);
        installer_check_mount("/pipe");
        boot_debug::returned(fbc, BootStep::PipeCheck);
    }
    else
        boot_debug::skip(fbc, BootStep::PipeCheck);
    boot_debug::begin(fbc, BootStep::Pty);
    pty_init();
    boot_debug::returned(fbc, BootStep::Pty);
    boot_debug::begin(fbc, BootStep::Fsgsbase);
    fsgsbase_init();
    boot_debug::returned(fbc, BootStep::Fsgsbase);
    if (installer_mode)
    {
        boot_debug::begin(fbc, BootStep::SocketMountpoint);
        installer_boot_require(installer::root_prepare_mountpoint("/sock"), "socket mountpoint");
        boot_debug::returned(fbc, BootStep::SocketMountpoint);
    }
    else
        boot_debug::skip(fbc, BootStep::SocketMountpoint);
    boot_debug::begin(fbc, BootStep::SocketFs);
    int socket_status = socketfs_setup();
    boot_debug::returned(fbc, BootStep::SocketFs);
    if (installer_mode)
    {
        boot_debug::begin(fbc, BootStep::SocketCheck);
        installer_boot_require(socket_status, "socket setup");
        installer_check_mount("/sock");
        boot_debug::returned(fbc, BootStep::SocketCheck);
        boot_debug::begin(fbc, BootStep::ProcMountpoint);
        installer_boot_require(installer::root_prepare_mountpoint("/proc"), "proc mountpoint");
        boot_debug::returned(fbc, BootStep::ProcMountpoint);
    }
    else
        boot_debug::skip(fbc, BootStep::SocketCheck, BootStep::ProcMountpoint);
    boot_debug::begin(fbc, BootStep::ProcFs);
    procfs_setup();
    boot_debug::returned(fbc, BootStep::ProcFs);
    if (installer_mode)
    {
        boot_debug::begin(fbc, BootStep::ProcCheck);
        installer_check_mount("/proc");
        boot_debug::returned(fbc, BootStep::ProcCheck);
    }
    else
        boot_debug::skip(fbc, BootStep::ProcCheck);
    // The installer has no network modules or normal-user session services.
    if (!installer_mode)
    {
        boot_debug::begin(fbc, BootStep::DnsFs);
        dnsfs_setup();
        boot_debug::returned(fbc, BootStep::DnsFs);
        boot_debug::begin(fbc, BootStep::NmFs);
        nmfs_setup();
        boot_debug::returned(fbc, BootStep::NmFs);
    }
    else
        boot_debug::skip(fbc, BootStep::DnsFs, BootStep::NmFs);
    boot_debug::begin(fbc, BootStep::Stdio);
    stdio_init();
    boot_debug::returned(fbc, BootStep::Stdio);

    boot_debug::begin(fbc, BootStep::Signals);
    signal_init();
    boot_debug::returned(fbc, BootStep::Signals);
    boot_debug::begin(fbc, BootStep::Syscalls);
    init_syscall();
    boot_debug::returned(fbc, BootStep::Syscalls);
    boot_debug::begin(fbc, BootStep::Xnet);
    if (int error = xnet_init()) write_serial_fmt("XNet worker initialization failed: %d\n", error);
    boot_debug::returned(fbc, BootStep::Xnet);
    boot_debug::begin(fbc, BootStep::Messages);
    init_message();
    boot_debug::returned(fbc, BootStep::Messages);
    boot_debug::begin(fbc, BootStep::InputMethod);
    ime_initialize();
    boot_debug::returned(fbc, BootStep::InputMethod);

    // 驱动初始化完成
    rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution) / 10 * 6,
         boot_progress_y + 7, {0x00, 0xa2, 0xe8});

    bool kernel_modules_enabled =
        (BootConfig.boot_flags & (BOOT_FLAG_SAFE_MODE | BOOT_FLAG_DISABLE_KMOD | BOOT_FLAG_INSTALLER)) == 0;
    if (kernel_modules_enabled) {
        boot_debug::begin(fbc, BootStep::Modules);
        module_setup();
        boot_debug::returned(fbc, BootStep::Modules);
        boot_debug::begin(fbc, BootStep::Dlinker);
        dlinker_init();
        boot_debug::returned(fbc, BootStep::Dlinker);
        boot_debug::begin(fbc, BootStep::LoadModules);
        load_all_kernel_module();
        boot_debug::returned(fbc, BootStep::LoadModules);
    } else {
        boot_debug::skip(fbc, BootStep::Modules, BootStep::LoadModules);
        write_serial_string("BOOT: kernel modules skipped by boot menu\n");
    }

    // 驱动初始化完成
    rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution) / 10 * 6,
         boot_progress_y + 7, {0x00, 0xa2, 0xe8});

    boot_debug::begin(fbc, BootStep::SmpReady);
    while (true)
    {
        __asm__ volatile("pause");
        boot_poll(nanoTime());
        if (__atomic_load_n(&scheduler_is_ready, __ATOMIC_ACQUIRE) ==
            __atomic_load_n(&xsi->cpu_count, __ATOMIC_ACQUIRE))
            break;
    }
    start_kvm_clock();
    boot_debug::returned(fbc, BootStep::SmpReady);

    boot_debug::begin(fbc, BootStep::AudioRuntime);
    audio_init();
    boot_debug::returned(fbc, BootStep::AudioRuntime);

    boot_debug::begin(fbc, BootStep::Reaper);
    init_reaper();
    boot_debug::returned(fbc, BootStep::Reaper);
    // Publish the permanent TX worker after all CPU queues exist. Bootstrap
    // output remains synchronous until this handoff succeeds.
    boot_debug::begin(fbc, BootStep::SerialRuntime);
    if (!serial_runtime_start()) write_serial_string("Serial TX worker initialization failed.\n");
    if (!serial_log_start()) write_serial_string("Serial file worker initialization failed.\n");
    boot_debug::returned(fbc, BootStep::SerialRuntime);
    acpi_runtime_start(&BootConfig);
    write_serial_string("Process Reaper is ready\n");
    if (!xj380_wsod_start()) write_serial_string("WSOD preparation worker failed\n");

    // 运行时工作线程初始化完成
    rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution) / 10 * 7,
         boot_progress_y + 7, {0x00, 0xa2, 0xe8});

    if (BootConfig.is_qemu == 1) pr_warn("XJ380 is running under the QEMU/BOCHS.\n");

    // create_kernel_thread((void *)tst, NULL, (char *)"1", NULL);
    boot_debug::begin(fbc, BootStep::StoragePolicy);
    if ((BootConfig.boot_flags & (BOOT_FLAG_SAFE_MODE | BOOT_FLAG_SAFE_STORAGE_IO)) != 0) {
        write_serial_string("AHCI: keeping conservative IO path by boot menu\n");
    } else if (ahci_is_qemu_environment()) {
        ahci_set_accel(true);
    } else {
        write_serial_string("AHCI: keeping conservative IO path on vmware/real hardware\n");
    }
    boot_debug::returned(fbc, BootStep::StoragePolicy);
    if (installer_mode)
    {
        boot_debug::begin(fbc, BootStep::InstallerEntry);
        installer_boot_require(start_installer_graphics(), "graphics start");
        boot_debug::returned(fbc, BootStep::InstallerEntry);
        boot_debug::skip(fbc, BootStep::UserSession, BootStep::UserProcess);
    }
    else
    {
        boot_debug::skip(fbc, BootStep::InstallerEntry);
        if (!kernel_modules_enabled)
        {
            boot_debug::begin(fbc, BootStep::UserSession);
            user_session_use_login();
            boot_debug::returned(fbc, BootStep::UserSession);
            boot_debug::begin(fbc, BootStep::UserProcess);
            create_user_process_from_file((char *)"/apps/system/shell/shell.elf", NULL, NULL);
            boot_debug::returned(fbc, BootStep::UserProcess);
        }
        else
            boot_debug::skip(fbc, BootStep::UserSession, BootStep::UserProcess);
    }

    // delay_s_hp(60);

    // uint64_t utsk = page_alloc_random(get_current_directory(), 114, PTE_PRESENT | PTE_USER);
    // memcpy((void *)utsk, (void *)test_task, 114);
    // create_user_thread((void *)utsk, NULL, (char *)"test_task2", ugp);

    // 初始化完成
    rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution) / 10 * 10,
         boot_progress_y + 7, {0x00, 0xa2, 0xe8});

    boot_debug::begin(fbc, BootStep::Scheduler);
    stop_boot_progress_animation();

    // Publish runtime IRQ policy before any CPU can dispatch a worker. A
    // pending timer can preempt immediately after STI, before the next store.
    no_interrupt = false;
    scheduler_start();
    open_interrupt;

    boot_debug::returned(fbc, BootStep::Scheduler);
    gpu_boot_display_release();

    // no_interrupt = true;
    // close_interrupt;
    // disable_scheduler();

    // enable_scheduler();
    // open_interrupt;
    // no_interrupt = false;

    while (true)
    {
        cpu_idle_once(no_interrupt);
    }
}
