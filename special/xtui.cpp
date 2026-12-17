#include <user/auth.h>
#include <highlight_notice.h>
#include <input_method.h>
#include <user/permissions.h>
#include <user/process_launch.h>
#include <user/environment.h>
#include <pipe.h>
#include <clipboard.h>
/* Product terminal/user XAPI must stay outside provider CLEAR_RUN. */
#include <graphics/GOP.hpp>
#include <graphics/sheet.h>
#include <graphics/window/window.h>
#include <cpu/longm.h>
#include <openxj380/syscall.h>
#include <ps2/keyboard.h>
#include <ps2/mouse.h>
#define OPENXJ380_XTUI_NO_GUI
#include <ahci/ahci.h>
#include <efi/boot.h>
#include <efi/efi.h>
#include <efi/fbc.h>
#include <font.h>
#include <fs/fatfs/fatfs.h>
#include <fs/partition.h>
#include <fs/vfs/devfs.h>
#include <fs/vfs/sys.h>
#include <fs/vfs/vfs.h>
#include <global_color.h>
#include <xapi_json.h>
#include <graphics/GOP.hpp>
#include <graphics/sheet.h>
#include <graphics/window/window.h>
#include <krlibc.h>
#include <mm/frame.h>
#include <mm/buddy.h>
#include <mm/memory.h>
#include <mm/uaccess.h>
#include <pci/pci.h>
#include <proto.hpp>
#include <power.h>
#include <rtc.h>
#include <serial_log.h>
#include <serial_overlay.h>
#include <syscall/pxapi.h>
#include <syscall/xapi_user.h>
#include <smp/smp.h>
#include <task/pcb.h>
#include <task/scheduler.h>
#include <task/termination.h>
#include <ttf.h>
#include <graphics/text_layout.h>
#include <syscall/syscall.h>
#include "../kernel/build_settings.h"
#include <user/ctrlmenu.h>
#include <user/runfile.h>
#include <user/settings.h>
#include <user/user.h>
#include <user/ui_language.h>
#include <wsod_product.h>
#include <errno.h>
#include "smbios_memory.h"

extern UserInfo *current_user;
static void migrate_user_settings_after_login(const char *username);
extern lock_queue *pcb_group_queue;
extern EFI_SYSTEM_TABLE *EFI_ST;
extern BOOT_CONFIG *EFI_BC;
extern mouse_dec ms_dec;

static int display_session_language = XJ380_LANGUAGE_ZH_CN;

int ui_language_snapshot()
{
    // The provider's readiness flag is atomic. It hides the previous account's
    // preference throughout login/logout, including the migration transaction.
    if (!user_session_is_ready()) return XJ380_LANGUAGE_ZH_CN;
    int language = __atomic_load_n(&display_session_language, __ATOMIC_ACQUIRE);
    return user_session_is_ready() ? language : XJ380_LANGUAGE_ZH_CN;
}

static void publish_ui_language(int language)
{
    __atomic_store_n(&display_session_language, xj380_language_normalize(language), __ATOMIC_RELEASE);
}

static constexpr uint32_t POWER_CONFIRM_WIDTH  = 420;
static constexpr uint32_t POWER_CONFIRM_HEIGHT = 142;
static constexpr uint32_t POWER_CONFIRM_OK_X1  = 204;
static constexpr uint32_t POWER_CONFIRM_OK_X2  = 294;
static constexpr uint32_t POWER_CONFIRM_BTN_Y1 = 100;
static constexpr uint32_t POWER_CONFIRM_BTN_Y2 = 126;
static constexpr uint64_t XAPI_WAIT_POLL_NS     = 1000000ULL;


uint64_t do_xapi_GetTime()
{
    tm t;
    time_read(&t);
    return mktime(&t);
}

static uint64_t p_xapi_wait_process_exit(uint64_t pid)
{
    if ((int64_t)pid <= 0) return (uint64_t)-EINVAL;
    return sys_wait4(pid, NULL, 0, NULL, 0, 0, NULL);
}

// p 开头的代表 private
void p_xapi_output_kernel(const char *str)
{
    if (str == NULL) return;

    pcb_t front_p = get_current_task()->parent_group;
    pcb_t caller = front_p;
    while (true)
    {
        if (front_p == NULL || front_p == kernel_group)
        {
            pr_warn("A program call xapi_Output, but cannot found parent terminal. \n");
            return;
        }
        if (front_p->xtttp_stc->is_shell)
        {
            // found it!
            if (str == NULL) {
                return;
            }

            char  *output    = front_p->xtttp_stc->output;
            size_t  out_cap  = sizeof(front_p->xtttp_stc->output);
            size_t  out_len  = strlen(output);
            size_t  str_len  = strlen(str);
            size_t  copy_len = str_len;

            if (out_len < out_cap - 1)
            {
                size_t avail = out_cap - out_len - 1;
                if (copy_len > avail) copy_len = avail;
                memcpy(output + out_len, str, copy_len);
                output[out_len + copy_len] = '\0';
            }

            front_p->xtttp_stc->output_lock = false;

            while (true)
            {
                if (front_p->xtttp_stc->output_lock) break;
                scheduler_sleep_ns(XAPI_WAIT_POLL_NS);
            }
            memset(front_p->xtttp_stc->output, 0, sizeof(front_p->xtttp_stc->output));
            return;
        }
        front_p = front_p->parent_task;
    }
}

static void p_xapi_free_argv(char **argv)
{
    if (argv == NULL) return;
    for (size_t i = 0; argv[i] != NULL; i++)
    {
        free(argv[i]);
    }
    free(argv);
}

static int p_xapi_copy_argv_from_user(char **user_argv, char ***out, size_t maximum = XAPI_RUN_ARG_MAX,
                                      size_t byte_limit = 0)
{
    if (out == NULL) return -EINVAL;
    *out = NULL;
    if (user_argv == NULL) return 0;

    page_directory_t *pagedir = xapi_current_pagedir();
    if (pagedir == NULL) return -EFAULT;

    char **argv = (char **)calloc(maximum + 1, sizeof(char *));
    if (argv == NULL) return -ENOMEM;

    size_t total_bytes = 0;
    for (size_t i = 0; i < maximum; i++)
    {
        char *user_arg = NULL;
        if (!copy_from_user_pagedir(pagedir, &user_arg, &user_argv[i], sizeof(user_arg)))
        {
            p_xapi_free_argv(argv);
            return -EFAULT;
        }
        if (user_arg == NULL)
        {
            *out = argv;
            return 0;
        }
        int ret = xapi_copy_string_from_user(&argv[i], user_arg, XAPI_USER_STRING_MAX);
        if (!ret)
        {
            total_bytes += strlen(argv[i]) + 1;
            if (byte_limit && total_bytes > byte_limit) ret = -E2BIG;
        }
        if (ret < 0)
        {
            p_xapi_free_argv(argv);
            return ret;
        }
    }

    p_xapi_free_argv(argv);
    return -E2BIG;
}

static size_t p_xapi_strnlen(const char *str, size_t max_len)
{
    if (str == NULL) return 0;
    size_t len = 0;
    while (len < max_len && str[len] != '\0') len++;
    return len;
}

void do_xapi_GetSystemVersion(uint64_t str)
{
    if (str == 0) return;
    copy_to_user_pagedir(xapi_current_pagedir(), (void *)str, OS_VERSION, strlen(OS_VERSION) + 1);
}

void do_xapi_GetCurrentUser(uint64_t dst)
{
    UserInfo *user = task_effective_user();
    if (dst == 0 || user == NULL) return;
    xapi_type_UserInfo info;
    memset(&info, 0, sizeof(info));
    strncpy(info.name, user->name, sizeof(info.name) - 1);
    info.user_type = user->user_type;
    copy_to_user_pagedir(xapi_current_pagedir(), (void *)dst, &info, sizeof(info));
}

uint64_t do_xapi_UserOobeRequired()
{
    return (uint64_t)(int64_t)user_auth_oobe_state();
}

uint64_t do_xapi_UserList(uint64_t buffer, uint64_t max_count)
{
    if (buffer == 0) return (uint64_t)-EINVAL;
    if (max_count > 128) max_count = 128;

    UserInfo users[128];
    memset(users, 0, sizeof(users));
    int count = user_session_list(users, (int)max_count);
    if (count < 0) return (uint64_t)count;

    xapi_type_LoginUserInfo out[128];
    memset(out, 0, sizeof(out));
    for (int i = 0; i < count; i++)
    {
        strncpy(out[i].name, users[i].name, sizeof(out[i].name) - 1);
        out[i].user_type = users[i].user_type;
    }

    if (count > 0 && !copy_to_user_pagedir(xapi_current_pagedir(), (void *)buffer, out,
                                           sizeof(xapi_type_LoginUserInfo) * (size_t)count))
    {
        return (uint64_t)-EFAULT;
    }
    return (uint64_t)count;
}

static bool login_language_file(vfs_node_t node)
{
    return node && !(node->type & (file_dir | file_symlink | file_block | file_stream | file_pipe | file_socket));
}

static int login_default_language()
{
    int language = XJ380_LANGUAGE_ZH_CN;
    vfs_node_t node = vfs_open_no_follow(XJ380_LANGUAGE_SEED_PATH);
    if (login_language_file(node))
    {
        char seed[16] = {};
        uint64_t bytes = node->size;
        size_t count = bytes < sizeof(seed) - 1 ? (size_t)bytes : sizeof(seed) - 1;
        if (count && vfs_read(node, seed, 0, count) == count) language = xj380_language_from_code(seed);
    }
    if (node) vfs_close(node);
    return language;
}

static bool login_language_json_bounded(const char *text)
{
    // The shared JSON parser is recursive. Account-owned files must not drive
    // unbounded kernel-stack recursion before authentication.
    unsigned depth = 0;
    bool quoted = false, escaped = false;
    for (; *text; ++text)
    {
        if (quoted)
        {
            if (escaped) escaped = false;
            else if (*text == '\\') escaped = true;
            else if (*text == '"') quoted = false;
        }
        else if (*text == '"') quoted = true;
        else if (*text == '{' || *text == '[')
        {
            if (++depth > 32) return false;
        }
        else if (*text == '}' || *text == ']')
        {
            if (!depth) return false;
            --depth;
        }
    }
    return !quoted && !depth;
}

static int login_account_language(const char *username, int fallback)
{
    char path[96];
    snprintf(path, sizeof(path), "/users/%s/settings.json", username);
    int language = -1;
    vfs_node_t node = vfs_open_no_follow(path);
    uint64_t bytes = node ? node->size : 0;
    if (login_language_file(node) && bytes > 0 && bytes <= 65535)
    {
        size_t length = (size_t)bytes;
        char *text = (char *)malloc(length + 1);
        if (text && vfs_read(node, text, 0, length) == length)
        {
            text[length] = 0;
            XJsonDocument document = {};
            if (!memchr(text, 0, length) && login_language_json_bounded(text) &&
                xapi_parseJson(text, &document) == XAPI_JSON_PARSE_OK && document.root &&
                document.root->type == XAPI_JSON_VALUE_OBJECT)
            {
                XJsonValue *value = xapi_jsonObjectGet(document.root, "language");
                if (value && value->type == XAPI_JSON_VALUE_NUMBER)
                    language = xj380_language_from_number(&value->as.numberValue);
            }
            xapi_freeJsonDocument(&document);
        }
        free(text);
    }
    if (node) vfs_close(node);
    if (language >= 0) return language;

    snprintf(path, sizeof(path), "/users/%s/settings.dat", username);
    SettingsDataFileFormat legacy = {};
    node = vfs_open_no_follow(path);
    bool valid = login_language_file(node) && node->size >= sizeof(legacy) &&
                 vfs_read(node, &legacy, 0, sizeof(legacy)) == sizeof(legacy);
    if (node) vfs_close(node);
    return valid ? xj380_language_normalize(legacy.Language) : fallback;
}

uint64_t do_xapi_GetLoginLanguage(uint64_t user_name)
{
    if (user_session_is_ready()) return (uint64_t)-EACCES;
    char *username = NULL;
    if (user_name)
    {
        int error = xapi_copy_string_from_user(&username, (const char *)user_name, 64);
        if (error < 0) return (uint64_t)(int64_t)error;
    }
    if (username && username[0])
    {
        // Accept only identities already exposed by UserList. The scoped VFS
        // policy also checks resolved paths, so links cannot escape the profile.
        UserInfo *users = (UserInfo *)calloc(128, sizeof(UserInfo));
        if (!users) { free(username); return (uint64_t)-ENOMEM; }
        int count = user_session_list(users, 128);
        bool found = false;
        for (int i = 0; i < count && i < 128; ++i)
            if (!strcmp(username, users[i].name)) found = true;
        free(users);
        if (!found)
        {
            free(username);
            return (uint64_t)(int64_t)(count < 0 ? count : -ENOENT);
        }
    }

    int language;
    {
        // The Login scope is used only to read the fixed installation seed
        // when no account exists. Only the resulting 0..6 ID leaves the kernel.
        PermissionProfileScope scope(username && username[0] ? username : "Login");
        language = login_default_language();
        if (username && username[0]) language = login_account_language(username, language);
    }
    free(username);
    return user_session_is_ready() ? (uint64_t)-EACCES : (uint64_t)language;
}

uint64_t do_xapi_UserLogin(uint64_t, uint64_t)
{
    return (uint64_t)-ENOSYS;
}

uint64_t do_xapi_UserCreateFirst(uint64_t, uint64_t)
{
    return (uint64_t)-ENOSYS;
}

void do_xapi_Output(char *str)
{
    char *kstr = NULL;
    if (xapi_copy_string_from_user(&kstr, str, XAPI_USER_STRING_MAX) < 0) return;
    p_xapi_output_kernel(kstr);
    free(kstr);
}

int do_xapi_Input(char *str, size_t capacity, uint64_t flags)
{
    if (str == NULL) return -EFAULT;
    if (capacity == 0 || capacity > XAPI_USER_STRING_MAX) return -EINVAL;
    if ((flags & ~((uint64_t)XAPI_INPUT_NO_ECHO)) != 0) return -EINVAL;

    pcb_t front_p = get_current_task()->parent_group;
    while (true)
    {
        if (front_p == NULL || front_p == kernel_group)
        {
            char input[XAPI_USER_STRING_MAX];
            size_t index = 0;
            size_t discarded = 0;
            while (true)
            {
                uint8_t value = get_keyboard_input();
                if (value == 0)
                {
                    scheduler_sleep_ns(XAPI_WAIT_POLL_NS);
                    continue;
                }
                if (value == '\b')
                {
                    if (discarded > 0) discarded--;
                    else if (index > 0) index--;
                    else continue;
                    if ((flags & XAPI_INPUT_NO_ECHO) == 0) write_serial_string("\b \b");
                    continue;
                }
                if (value == '\n')
                {
                    write_serial_string("\n");
                    break;
                }
                if (value >= 32 && value < 127)
                {
                    if (index < capacity - 1) input[index++] = (char)value;
                    else if (discarded != (~(size_t)0)) discarded++;
                    if ((flags & XAPI_INPUT_NO_ECHO) == 0)
                    {
                        char echo[2] = {(char)value, '\0'};
                        write_serial_string(echo);
                    }
                }
            }
            input[index] = '\0';
            bool copied = copy_to_user_pagedir(xapi_current_pagedir(), str, input, index + 1);
            if ((flags & XAPI_INPUT_NO_ECHO) != 0) memset(input, 0, sizeof(input));
            return copied ? 0 : -EFAULT;
        }
        if (front_p->xtttp_stc->is_shell)
        {
            // 等待命令行输入
            front_p->xtttp_stc->wait_for_input = true;
            while (true)
            {
                if (front_p->xtttp_stc->input_lock) break;
                scheduler_sleep_ns(XAPI_WAIT_POLL_NS);
            }
            size_t input_len = p_xapi_strnlen(front_p->xtttp_stc->input, sizeof(front_p->xtttp_stc->input) - 1);
            while (input_len > 0 && (front_p->xtttp_stc->input[input_len - 1] == '\n' ||
                                     front_p->xtttp_stc->input[input_len - 1] == '\r'))
                input_len--;
            front_p->xtttp_stc->input[input_len] = '\0';
            if (input_len >= capacity) input_len = capacity - 1;
            bool copied = copy_to_user_pagedir(xapi_current_pagedir(), str, front_p->xtttp_stc->input, input_len);
            char terminator = '\0';
            if (copied) copied = copy_to_user_pagedir(xapi_current_pagedir(), str + input_len, &terminator, 1);
            memset(front_p->xtttp_stc->input, 0, sizeof(front_p->xtttp_stc->input));
            front_p->xtttp_stc->input_lock = false;
            front_p->xtttp_stc->wait_for_input = false;
            return copied ? 0 : -EFAULT;
        }
        front_p = front_p->parent_task;
    }
}

char do_xapi_Getch()
{
    pcb_t front_p = get_current_task()->parent_group;
    while (true)
    {
        if (front_p == NULL || front_p == kernel_group)
        {
            pr_warn("A program call xapi_Getch, but cannot found parent terminal. \n");
            return 0;
        }
        if (front_p->xtttp_stc->is_shell)
        {
            while (true)
            {
                int value = message_getch_try(front_p->xtttp_stc);
                if (value >= 0) return (char)value;
                scheduler_sleep_ns(XAPI_WAIT_POLL_NS);
            }
        }
        front_p = front_p->parent_task;
    }
}

void do_xapi_Endline()
{
    p_xapi_output_kernel("\n");
}

void do_xapi_Printline(char *str)
{
    char *kstr = NULL;
    if (xapi_copy_string_from_user(&kstr, str, XAPI_USER_STRING_MAX) < 0) return;
    size_t len = p_xapi_strnlen(kstr, XAPI_USER_STRING_MAX - 2);
    kstr[len] = '\n';
    kstr[len + 1] = '\0';
    p_xapi_output_kernel(kstr);
    free(kstr);
}

void do_xapi_OutputSerial(char *str)
{
    KernelOperationScope operation;
    char *kstr = nullptr;
    if (xapi_copy_string_from_user(&kstr, str, XAPI_USER_STRING_MAX) < 0) return;
    constexpr char prefix[] = "[XAPI: OutputSerial] ";
    constexpr size_t prefix_length = sizeof(prefix) - 1;
    char record[prefix_length + XAPI_USER_STRING_MAX];
    const size_t length = strlen(kstr);
    memcpy(record, prefix, prefix_length);
    memcpy(record + prefix_length, kstr, length + 1);
    free(kstr);

    if (!length) return;
    serial_output_observer(record);
    serial_crash_record(record, prefix_length + length);
    // OutputSerial is also used from UI and input paths. Do not make the
    // caller wait for a synchronous VFS/FAT write; the serial log worker
    // persists this record from its bounded buffer.
    serial_log_append(record, prefix_length + length);
    write_serial_xapi(record + prefix_length);
}

void do_xapi_Printf(char *str)
{
    do_xapi_Output(str);
}

void do_xapi_Sleep(uint64_t ms)
{
    uint64_t nano = ms * 1000000ULL;
    if (ms != 0 && nano / 1000000ULL != ms) nano = (uint64_t)-1;
    scheduler_sleep_ns(nano);
}

void do_xapi_GetTimeX(uint64_t tt)
{
    if (!tt) { return; }
    tm local;
    memset(&local, 0, sizeof(local));
    time_read(&local);
    copy_to_user_pagedir(get_current_task()->parent_group->pagedir, (void *)tt, &local, sizeof(local));
}

extern XSK_SMP_INFO *xsi;
extern volatile uint64_t system_cpu_total_ticks;
extern volatile uint64_t system_cpu_busy_ticks;

static uint64_t installed_memory_kib;

void init_xapi_memory_size(const EFI_SYSTEM_TABLE &system, const MEMORY_MAP &memory_map)
{
    // init_frame has validated the map. Cache the result before boot-services data can be reused.
    const boot_memory::MapView map = {phys_to_virt(reinterpret_cast<uintptr_t>(memory_map.Buffer)),
                                      memory_map.MapSize, memory_map.MapSize, memory_map.DescriptorSize};
    installed_memory_kib = smbios_memory::installed_kib(system, map, frame_allocator.origin_frames * (PAGE_SIZE / 1024));
    if (installed_memory_kib)
        write_serial_fmt_heapless("SMBIOS installed memory: %llu KiB\n", (unsigned long long)installed_memory_kib);
    else
        write_serial_string("SMBIOS installed memory unavailable. Reporting managed memory.\n");
}

uint64_t do_xapi_GetMemorySize()
{
    if (installed_memory_kib) return installed_memory_kib;
    // The buddy allocator's managed page counts are set during boot.
    uint64_t managed_pages = 0;
    for (const zone_t *zone : zones)
    {
        if (zone != NULL) managed_pages += zone->managed_pages;
    }
    return managed_pages * (PAGE_SIZE / 1024);
}

uint64_t do_xapi_QueryRunEnv()
{
    return qemu_detected() ? XAPI_RUN_ENV_FLAG_QEMU : 0;
}

uint64_t do_xapi_GetSystemStats(uint64_t buffer)
{
    if (buffer == 0) return (uint64_t)-EINVAL;

    XapiSystemStats stats;
    memset(&stats, 0, sizeof(stats));
    stats.cpu_total_ticks = __atomic_load_n(&system_cpu_total_ticks, __ATOMIC_RELAXED);
    stats.cpu_busy_ticks  = __atomic_load_n(&system_cpu_busy_ticks, __ATOMIC_RELAXED);
    stats.cpu_count       = xsi != NULL ? xsi->cpu_count : 1;
    stats.timestamp_ns    = nanoTime();

    for (int i = 0; i < __MAX_NR_ZONES; ++i)
    {
        zone_t *zone = zones[i];
        if (zone == NULL) continue;
        spin_lock(&zone->allocator.lock);
        stats.memory_total_bytes += zone->managed_pages * PAGE_SIZE;
        stats.memory_free_bytes += zone->free_pages * PAGE_SIZE;
        spin_unlock(&zone->allocator.lock);
    }

    if (!copy_to_user_pagedir(xapi_current_pagedir(), (void *)buffer, &stats, sizeof(stats)))
        return (uint64_t)-EFAULT;
    return 0;
}

static uint32_t control_center_launch_in_progress = 0;
static int launch_control_center_environment(pcb_t parent, char **argv, ProcessCredentialSource source,
                                              char *const *envp, const char *cwd);

int xj380_launch_control_center(pcb_t parent, char *argv[])
{
    return xj380_launch_control_center_with_credentials(parent, argv, XPCS_SESSION);
}

int xj380_launch_control_center_with_credentials(pcb_t parent, char *argv[], ProcessCredentialSource source)
{
    return launch_control_center_environment(parent, argv, source, NULL, NULL);
}

static int launch_control_center_environment(pcb_t parent, char **argv, ProcessCredentialSource source,
                                              char *const *envp, const char *cwd)
{
    // Reserve the launch before checking the process table: ELF loading can
    // yield before the new process has published its executable path.
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&control_center_launch_in_progress, &expected, 1, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return -EAGAIN;

    int pid = -1;
    if (pcb_group_queue != NULL)
    {
        spin_lock(&pcb_group_queue->lock);
        queue_foreach(pcb_group_queue, node)
        {
            pcb_t process = (pcb_t)node->data;
            if (process == NULL || process->exe_path == NULL) continue;
            if (process->status == DEATH || process->status == OUT || process->status == ZOMBIE) continue;
            if (strcmp(process->exe_path, XJ380_CTRLMENU_PATH) == 0 &&
                permissions_launch_matches(process, parent, source))
            {
                // Copy the PID while locked; the process may exit after unlock.
                pid = (int)process->pid;
                break;
            }
        }
        spin_unlock(&pcb_group_queue->lock);
    }

    if (pid < 0 && !envp && !cwd) pid = ime_launch_manager(parent, argv, source);
    else if (pid < 0)
    {
        tcb_t task = get_current_task();
        if (!task) pid = -ESRCH;
        else
        {
            auto previous_role = task->ime_launch_role;
            task->ime_launch_role = 2;
            ProcessLaunchOptions options;
            options.credentials = source;
            options.envp = envp;
            options.cwd = cwd;
            pid = create_user_process_with_options((char *)XJ380_CTRLMENU_PATH, parent, argv, options);
            task->ime_launch_role = previous_role;
        }
    }
    // The process table protects the running instance. Release this reservation
    // after both successful and failed launches so a later request can retry.
    __atomic_store_n(&control_center_launch_in_progress, 0, __ATOMIC_RELEASE);
    return pid;
}

void do_xapi_Run(char *path)
{
    char *upath = NULL;
    if (xapi_copy_string_from_user(&upath, path, XAPI_USER_PATH_MAX) < 0) return;
    char  *fpath = vfs_cwd_path_build(upath);
    free(upath);
    if (fpath == NULL) return;
    if (strcmp(fpath, XJ380_CTRLMENU_PATH) == 0)
        xj380_launch_control_center_with_credentials(get_current_task()->parent_group, NULL, XPCS_VISITOR);
    else
        runfile(fpath, XPCS_VISITOR);
    free(fpath);
}

static uint64_t spawn_from_user(char *path, char **argv, ProcessCredentialSource source, char **envp = NULL,
                                char *cwd = NULL)
{
    char *upath = NULL;
    int ret = xapi_copy_string_from_user(&upath, path, XAPI_USER_PATH_MAX);
    if (ret < 0) return (uint64_t)ret;

    char *fpath = vfs_cwd_path_build(upath);
    free(upath);
    if (fpath == NULL) return (uint64_t)-ENOENT;

    char **kargv = NULL;
    ret = p_xapi_copy_argv_from_user(argv, &kargv);
    if (ret < 0)
    {
        free(fpath);
        return (uint64_t)ret;
    }
    char **kenvp = NULL;
    ret = p_xapi_copy_argv_from_user(envp, &kenvp, ENVIRONMENT_COUNT_MAX + 1, ENVIRONMENT_FILE_MAX);
    if (ret < 0)
    {
        p_xapi_free_argv(kargv);
        free(fpath);
        return (uint64_t)ret;
    }
    char *working_directory = NULL;
    if (cwd)
    {
        char *user_cwd = NULL;
        ret = xapi_copy_string_from_user(&user_cwd, cwd, XAPI_USER_PATH_MAX);
        if (ret >= 0)
        {
            working_directory = vfs_cwd_path_build(user_cwd);
            free(user_cwd);
            if (!working_directory) ret = -ENOMEM;
        }
        if (ret < 0)
        {
            p_xapi_free_argv(kargv);
            p_xapi_free_argv(kenvp);
            free(fpath);
            return (uint64_t)ret;
        }
    }
    // Validate limits and syntax before creating a child, including empty envp.
    EnvironmentTable validated = {};
    for (size_t i = 0; kenvp && kenvp[i] && !ret; ++i)
        ret = environment_set(&validated, kenvp[i]);
    environment_free(validated.values);
    if (ret < 0)
    {
        p_xapi_free_argv(kargv);
        p_xapi_free_argv(kenvp);
        free(working_directory);
        free(fpath);
        return (uint64_t)ret;
    }
    write_serial_fmt("[busybox-debug] do_xapi_RunArgs fpath=%s\n", fpath);
    if (kargv != NULL)
    {
        for (int i = 0; kargv[i] != NULL; i++)
        {
            write_serial_fmt("[busybox-debug] do_xapi_RunArgs argv[%d]=%s\n", i, kargv[i]);
        }
    }

    if (strcmp(fpath, XJ380_CTRLMENU_PATH) == 0)
        ret = launch_control_center_environment(get_current_task()->parent_group, kargv, source, kenvp,
                                                  working_directory);
    else
    {
        ProcessLaunchOptions options;
        options.credentials = source;
        options.envp = kenvp;
        options.cwd = working_directory;
        ret = create_user_process_with_options(fpath, get_current_task()->parent_group, kargv, options);
    }
    p_xapi_free_argv(kargv);
    p_xapi_free_argv(kenvp);
    free(working_directory);
    free(fpath);
    return (uint64_t)ret;
}

uint64_t do_xapi_RunArgs(char *path, char **argv)
{
    return spawn_from_user(path, argv, XPCS_VISITOR);
}

uint64_t do_xapi_SpawnInherited(char *path, char **argv)
{
    return spawn_from_user(path, argv, XPCS_INHERIT);
}

uint64_t do_xapi_RunEnv(char *path, char **argv, char **envp, char *cwd)
{
    return spawn_from_user(path, argv, XPCS_VISITOR, envp, cwd);
}

uint64_t do_xapi_Environment(uint64_t buffer, uint64_t capacity, uint64_t reload)
{
    UserInfo *user = task_effective_user();
    char username[64];
    memcpy(username, user->name, sizeof(username));
    username[sizeof(username) - 1] = 0;
    int error = reload ? environment_reload(username) : 0;
    if (error) return (uint64_t)(int64_t)error;
    size_t count = 0;
    char **values = environment_for_user(username, &count);
    if (!values) return (uint64_t)-ENOMEM;
    size_t length = 1;
    for (size_t i = 0; i < count; ++i) length += strlen(values[i]) + 1;
    if (!buffer) { environment_free(values); return length; }
    if (capacity < length) { environment_free(values); return (uint64_t)-ERANGE; }
    char *packed = (char *)calloc(length, 1);
    if (!packed) { environment_free(values); return (uint64_t)-ENOMEM; }
    size_t offset = 0;
    for (size_t i = 0; i < count; ++i)
    {
        size_t size = strlen(values[i]) + 1;
        memcpy(packed + offset, values[i], size);
        offset += size;
    }
    bool ok = copy_to_user_pagedir(xapi_current_pagedir(), (void *)buffer, packed, length);
    free(packed);
    environment_free(values);
    return ok ? length : (uint64_t)-EFAULT;
}

uint64_t do_xapi_MapMemory(uint64_t ptr, uint64_t size, uint32_t flags)
{
    uint64_t ret = -1;
    if (size == 0 || check_user_overflow(ptr, size)) return ret;
    flags |= PTE_USER;
    if (ptr == NULL)
    {
        ret = page_alloc_random(get_current_task()->parent_group->pagedir, size, flags);
    }
    else
    {
        page_map_range_to_random(get_current_task()->parent_group->pagedir, ptr, size, flags);
        ret = ptr;
    }
    return ret;
}

uint64_t do_xapi_FileDialog(uint64_t mode, uint64_t title, uint64_t initial_path, uint64_t out_path, uint64_t out_size)
{
    if (out_path == 0 || out_size == 0) return (uint64_t)-EINVAL;
    page_directory_t *caller_pagedir = get_current_task()->parent_group->pagedir;
    if (!user_range_mapped(caller_pagedir, (void *)out_path, MIN((size_t)out_size, (size_t)256)))
        return (uint64_t)-EFAULT;
    char *dialog_title = NULL;
    char *dialog_path = NULL;

    if (title != 0)
    {
        int ret = xapi_copy_string_from_user(&dialog_title, (const char *)title, XAPI_USER_STRING_MAX);
        if (ret < 0) return (uint64_t)ret;
    }
    if (initial_path != 0)
    {
        int ret = xapi_copy_string_from_user(&dialog_path, (const char *)initial_path, XAPI_USER_PATH_MAX);
        if (ret < 0)
        {
            free(dialog_title);
            return (uint64_t)ret;
        }
    }

    char mode_buf[16];
    snprintf(mode_buf, sizeof(mode_buf), "%llu", (unsigned long long)mode);
    char result_fd[16];
    snprintf(result_fd, sizeof(result_fd), "%d", XJ380_FILE_DIALOG_RESULT_FD);
    char *argv[6];
    argv[0] = (char *)XJ380_FILE_DIALOG_PATH;
    argv[1] = mode_buf;
    argv[2] = dialog_title != NULL ? dialog_title : (char *)"";
    argv[3] = dialog_path != NULL ? dialog_path : (char *)"";
    argv[4] = result_fd;
    argv[5] = NULL;

    vfs_node_t reader, writer;
    int pid = pipefs_create_pair(&reader, &writer);
    if (pid < 0)
    {
        free(dialog_title);
        free(dialog_path);
        return (uint64_t)pid;
    }
    PermissionDialogReaderScope result(reader);
    ProcessLaunchOptions options;
    options.credentials = XPCS_VISITOR;
    options.file_dialog = true;
    options.result_writer = writer;
    {
        PermissionDialogLaunchScope scope;
        pid = create_user_process_with_options((char *)XJ380_FILE_DIALOG_PATH, get_current_task()->parent_group,
                                               argv, options);
    }
    switch_page_directory(caller_pagedir);
    free(dialog_title);
    free(dialog_path);
    if (pid < 0) return (uint64_t)pid;

    uint64_t wait_ret = p_xapi_wait_process_exit((uint64_t)pid);
    switch_page_directory(caller_pagedir);
    if ((int64_t)wait_ret < 0) return wait_ret;

    // The fixed picker writes at most 255 bytes, smaller than the private pipe
    // buffer. Waiting before reading therefore cannot block its result writer.
    char buffer[256] = {};
    size_t bytes = vfs_read(reader, buffer, 0, sizeof(buffer) - 1);
    if ((int64_t)bytes < 0) return (uint64_t)-(vfs_last_error() ? vfs_last_error() : EIO);
    if (bytes >= sizeof(buffer)) return (uint64_t)-EIO;
    size_t copy_bytes = MIN((size_t)out_size, bytes + 1);
    buffer[copy_bytes - 1] = '\0';
    if (!copy_to_user_pagedir(caller_pagedir, (void *)out_path, buffer, copy_bytes)) return (uint64_t)-EFAULT;
    return 0;
}

extern int clock_hour_offset;

static int settings_json_normalize_language(int language)
{
    return xj380_language_normalize(language);
}

static bool migrate_settings_resource_path(char *path, size_t capacity)
{
    if (strncmp(path, "/system/", 8)) return false;
    const char *relative = path + 8;
    const char *directories[] = {"font", "icon", "theme", "foxland"};
    bool legacy = false;
    for (const char *directory : directories)
    {
        size_t length = strlen(directory);
        if (!strncmp(relative, directory, length) && (!relative[length] || relative[length] == '/')) legacy = true;
    }
    size_t length = strlen(relative);
    if (!strchr(relative, '/') && length > 4 && !strcmp(relative + length - 4, ".png")) legacy = true;
    if (!legacy || strlen(path) + 10 >= capacity) return false;
    memmove(path + 18, relative, length + 1);
    memcpy(path, "/system/resources/", 18);
    return true;
}

static bool settings_resources_need_migration(const XJsonValue *root)
{
    const char *keys[] = {"background", "ctrlmenu_background"};
    for (const char *key : keys)
    {
        const XJsonValue *value = xapi_jsonObjectGet(root, key);
        if (!value || value->type != XAPI_JSON_VALUE_STRING || !value->as.stringValue) continue;
        char path[256];
        if (strlen(value->as.stringValue) >= sizeof(path)) continue;
        strcpy(path, value->as.stringValue);
        if (migrate_settings_resource_path(path, sizeof(path))) return true;
    }
    return false;
}

static void settings_apply_wheel_reverse(const XJsonValue *root)
{
    bool enabled = false;
    if (root != NULL && root->type == XAPI_JSON_VALUE_OBJECT)
    {
        XJsonValue *value = xapi_jsonObjectGet(root, "wheel_reverse");
        enabled = value != NULL && value->type == XAPI_JSON_VALUE_BOOL && value->as.boolValue;
    }
    set_mouse_wheel_reverse(enabled);
}

static uint64_t settings_json_number(const XJsonValue *root, const char *key, uint64_t fallback)
{
    if (root == NULL || root->type != XAPI_JSON_VALUE_OBJECT || key == NULL) return fallback;
    XJsonValue *value = xapi_jsonObjectGet(root, key);
    if (value == NULL || value->type != XAPI_JSON_VALUE_NUMBER || value->as.numberValue < 0)
        return fallback;
    return (uint64_t)value->as.numberValue;
}

static void settings_apply_input_settings(const XJsonValue *root)
{
    uint64_t layout = settings_json_number(root, "keyboard_layout", KEYBOARD_LAYOUT_US);
    uint64_t repeat_rate = settings_json_number(root, "keyboard_repeat_rate", 40);
    uint64_t repeat_delay = settings_json_number(root, "keyboard_repeat_delay", 500);
    uint64_t long_press = settings_json_number(root, "keyboard_long_press", 500);
    uint64_t pointer_speed = settings_json_number(root, "mouse_pointer_speed", 100);
    uint64_t double_click = settings_json_number(root, "mouse_double_click", XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS);
    keyboard_set_settings(layout, repeat_rate, repeat_delay, long_press);
    mouse_set_settings(pointer_speed, double_click);
    X64_REGS regs = {};
    regs.rdi = layout;
    regs.rsi = repeat_rate;
    regs.rdx = repeat_delay;
    regs.r10 = long_press;
    regs.r8 = pointer_speed;
    regs.r9 = double_click;
    OpenXJ380Socket_DispatchSyscall(SXAH_SET_INPUT_SETTINGS, &regs);
}

static bool settings_json_append(char *buffer, size_t capacity, size_t *position, const char *value)
{
    if (buffer == NULL || position == NULL || value == NULL || *position >= capacity) return false;
    size_t length = strlen(value);
    if (length >= capacity - *position) return false;
    memcpy(buffer + *position, value, length);
    *position += length;
    buffer[*position] = '\0';
    return true;
}

static bool settings_json_append_int(char *buffer, size_t capacity, size_t *position, int value)
{
    char number[32];
    size_t length = 0;
    bool negative = value < 0;
    unsigned int magnitude = negative ? (unsigned int)(-(value + 1)) + 1U : (unsigned int)value;
    do
    {
        number[length++] = (char)('0' + (magnitude % 10U));
        magnitude /= 10U;
    } while (magnitude != 0 && length < sizeof(number) - 1);
    if (negative && length < sizeof(number) - 1) number[length++] = '-';
    for (size_t left = 0, right = length - 1; left < right; left++, right--)
    {
        char digit = number[left];
        number[left] = number[right];
        number[right] = digit;
    }
    number[length] = '\0';
    return settings_json_append(buffer, capacity, position, number);
}

static void settings_json_escape(const char *value, char *buffer, size_t capacity)
{
    size_t position = 0;
    if (buffer == NULL || capacity == 0) return;
    buffer[0] = '\0';
    for (const char *cursor = value != NULL ? value : ""; *cursor != '\0' && position + 1 < capacity; cursor++)
    {
        const char *escaped = NULL;
        char one[2] = {*cursor, '\0'};
        switch (*cursor)
        {
        case '\\': escaped = "\\\\"; break;
        case '"': escaped = "\\\""; break;
        case '\n': escaped = "\\n"; break;
        case '\r': escaped = "\\r"; break;
        case '\t': escaped = "\\t"; break;
        default: escaped = one; break;
        }
        size_t length = strlen(escaped);
        if (position + length >= capacity) break;
        memcpy(buffer + position, escaped, length);
        position += length;
        buffer[position] = '\0';
    }
}

static bool settings_json_append_quoted(char *buffer, size_t capacity, size_t *position, const char *value)
{
    if (!settings_json_append(buffer, capacity, position, "\"")) return false;
    for (const char *cursor = value != NULL ? value : ""; *cursor != '\0'; cursor++)
    {
        const char *escaped = NULL;
        char        one[2] = {*cursor, '\0'};
        switch (*cursor)
        {
        case '\\': escaped = "\\\\"; break;
        case '\"': escaped = "\\\""; break;
        case '\n': escaped = "\\n"; break;
        case '\r': escaped = "\\r"; break;
        case '\t': escaped = "\\t"; break;
        default: escaped = one; break;
        }
        if (!settings_json_append(buffer, capacity, position, escaped)) return false;
    }
    return settings_json_append(buffer, capacity, position, "\"");
}

static bool settings_json_append_value(char *buffer, size_t capacity, size_t *position,
                                       const XJsonValue *value)
{
    if (value == NULL) return settings_json_append(buffer, capacity, position, "null");

    if (value->type == XAPI_JSON_VALUE_NULL)
        return settings_json_append(buffer, capacity, position, "null");
    if (value->type == XAPI_JSON_VALUE_BOOL)
        return settings_json_append(buffer, capacity, position, value->as.boolValue ? "true" : "false");
    if (value->type == XAPI_JSON_VALUE_NUMBER)
        return settings_json_append_int(buffer, capacity, position, (int)value->as.numberValue);
    if (value->type == XAPI_JSON_VALUE_STRING)
        return settings_json_append_quoted(buffer, capacity, position, value->as.stringValue);
    if (value->type == XAPI_JSON_VALUE_ARRAY)
    {
        if (!settings_json_append(buffer, capacity, position, "[")) return false;
        bool first = true;
        for (const XJsonValue *item = value->as.arrayValue; item != NULL; item = item->next)
        {
            if (!first && !settings_json_append(buffer, capacity, position, ",")) return false;
            if (!settings_json_append_value(buffer, capacity, position, item)) return false;
            first = false;
        }
        return settings_json_append(buffer, capacity, position, "]");
    }
    if (value->type == XAPI_JSON_VALUE_OBJECT)
    {
        if (!settings_json_append(buffer, capacity, position, "{")) return false;
        bool first = true;
        for (const XJsonObjectEntry *entry = value->as.objectValue; entry != NULL; entry = entry->next)
        {
            if (!first && !settings_json_append(buffer, capacity, position, ",")) return false;
            if (!settings_json_append_quoted(buffer, capacity, position, entry->key) ||
                !settings_json_append(buffer, capacity, position, ":") ||
                !settings_json_append_value(buffer, capacity, position, entry->value))
                return false;
            first = false;
        }
        return settings_json_append(buffer, capacity, position, "}");
    }
    return false;
}

static bool settings_json_write_defaults(const char *username, const XJsonValue *existing_root,
                                         const SettingsDataFileFormat *legacy)
{
    if (username == NULL || username[0] == '\0') return false;

    char path[256];
    snprintf(path, sizeof(path), "/users/%s/settings.json", username);

    char background[256];
    char ctrlmenu_background[256];
    memset(background, 0, sizeof(background));
    memset(ctrlmenu_background, 0, sizeof(ctrlmenu_background));
    strcpy(background, "/system/resources/image/background2.png");
    strcpy(ctrlmenu_background, "/system/resources/image/background3.png");
    int timezone = 8;
    int language = XJ380_LANGUAGE_ZH_CN;

    bool has_background = false;
    bool has_timezone = false;
    bool has_language = false;
    if (existing_root != NULL && existing_root->type == XAPI_JSON_VALUE_OBJECT)
    {
        XJsonValue *value = xapi_jsonObjectGet(existing_root, "background");
        if (value != NULL && value->type == XAPI_JSON_VALUE_STRING && value->as.stringValue != NULL)
        {
            strncpy(background, value->as.stringValue, sizeof(background) - 1);
            background[sizeof(background) - 1] = '\0';
            has_background = true;
        }
        value = xapi_jsonObjectGet(existing_root, "ctrlmenu_background");
        if (value != NULL && value->type == XAPI_JSON_VALUE_STRING && value->as.stringValue != NULL)
        {
            strncpy(ctrlmenu_background, value->as.stringValue, sizeof(ctrlmenu_background) - 1);
            ctrlmenu_background[sizeof(ctrlmenu_background) - 1] = '\0';
        }
        value = xapi_jsonObjectGet(existing_root, "timezone");
        if (value != NULL && value->type == XAPI_JSON_VALUE_NUMBER)
        {
            timezone = (int)value->as.numberValue;
            has_timezone = true;
        }
        value = xapi_jsonObjectGet(existing_root, "language");
        if (value != NULL && value->type == XAPI_JSON_VALUE_NUMBER)
        {
            language = xj380_language_from_number(&value->as.numberValue);
            has_language = true;
        }
    }

    if (legacy != NULL)
    {
        char legacy_background[sizeof(legacy->BackgroundFilePath)];
        memcpy(legacy_background, legacy->BackgroundFilePath, sizeof(legacy_background));
        legacy_background[sizeof(legacy_background) - 1] = '\0';
        if (!has_background && legacy_background[0] != '\0')
        {
            strncpy(background, legacy_background, sizeof(background) - 1);
            background[sizeof(background) - 1] = '\0';
            has_background = true;
        }
        if (!has_timezone) timezone = legacy->ClockHourOffset;
        if (!has_language) language = settings_json_normalize_language(legacy->Language);
    }

    migrate_settings_resource_path(background, sizeof(background));
    migrate_settings_resource_path(ctrlmenu_background, sizeof(ctrlmenu_background));

    // Keep arbitrary JSON settings intact while replacing or adding the
    // migrated settings and the independent Control Center/login background.
    const size_t json_capacity = 131072;
    char *json = (char *)malloc(json_capacity);
    if (json == NULL) return false;
    size_t position = 0;
    json[0] = '\0';
    bool emitted_background = false;
    bool emitted_ctrlmenu_background = false;
    bool emitted_timezone = false;
    bool emitted_language = false;
    bool first = true;
    bool ok = settings_json_append(json, json_capacity, &position, "{");
    if (ok && existing_root != NULL && existing_root->type == XAPI_JSON_VALUE_OBJECT)
    {
        for (const XJsonObjectEntry *entry = existing_root->as.objectValue; entry != NULL; entry = entry->next)
        {
            const char *key = entry->key != NULL ? entry->key : "";
            bool is_background = strcmp(key, "background") == 0;
            bool is_ctrlmenu_background = strcmp(key, "ctrlmenu_background") == 0;
            bool is_timezone = strcmp(key, "timezone") == 0;
            bool is_language = strcmp(key, "language") == 0;
            if ((is_background && emitted_background) || (is_ctrlmenu_background && emitted_ctrlmenu_background) ||
                (is_timezone && emitted_timezone) ||
                (is_language && emitted_language))
                continue;
            if (!first && !settings_json_append(json, json_capacity, &position, ",")) { ok = false; break; }
            if (!settings_json_append_quoted(json, json_capacity, &position, key) ||
                !settings_json_append(json, json_capacity, &position, ":"))
            {
                ok = false;
                break;
            }
            if (is_background)
            {
                ok = settings_json_append_quoted(json, json_capacity, &position, background);
                emitted_background = true;
            }
            else if (is_ctrlmenu_background)
            {
                ok = settings_json_append_quoted(json, json_capacity, &position, ctrlmenu_background);
                emitted_ctrlmenu_background = true;
            }
            else if (is_timezone)
            {
                ok = settings_json_append_int(json, json_capacity, &position, timezone);
                emitted_timezone = true;
            }
            else if (is_language)
            {
                ok = settings_json_append_int(json, json_capacity, &position, language);
                emitted_language = true;
            }
            else
            {
                ok = settings_json_append_value(json, json_capacity, &position, entry->value);
            }
            if (!ok) break;
            first = false;
        }
    }
    if (ok && !emitted_background)
    {
        if (!first) ok = settings_json_append(json, json_capacity, &position, ",");
        ok = ok && settings_json_append_quoted(json, json_capacity, &position, "background") &&
             settings_json_append(json, json_capacity, &position, ":") &&
             settings_json_append_quoted(json, json_capacity, &position, background);
        emitted_background = true;
        first = false;
    }
    if (ok && !emitted_timezone)
    {
        if (!first) ok = settings_json_append(json, json_capacity, &position, ",");
        ok = ok && settings_json_append_quoted(json, json_capacity, &position, "timezone") &&
             settings_json_append(json, json_capacity, &position, ":") &&
             settings_json_append_int(json, json_capacity, &position, timezone);
        emitted_timezone = true;
        first = false;
    }
    if (ok && !emitted_ctrlmenu_background)
    {
        if (!first) ok = settings_json_append(json, json_capacity, &position, ",");
        ok = ok && settings_json_append_quoted(json, json_capacity, &position, "ctrlmenu_background") &&
             settings_json_append(json, json_capacity, &position, ":") &&
             settings_json_append_quoted(json, json_capacity, &position, ctrlmenu_background);
        emitted_ctrlmenu_background = true;
        first = false;
    }
    if (ok && !emitted_language)
    {
        if (!first) ok = settings_json_append(json, json_capacity, &position, ",");
        ok = ok && settings_json_append_quoted(json, json_capacity, &position, "language") &&
             settings_json_append(json, json_capacity, &position, ":") &&
             settings_json_append_int(json, json_capacity, &position, language);
        emitted_language = true;
        first = false;
    }
    ok = ok && settings_json_append(json, json_capacity, &position, "}");
    if (!ok)
    {
        free(json);
        return false;
    }

    vfs_node_t node = vfs_open_no_follow(path);
    if (node == NULL)
    {
        if (vfs_mkfile(path) != EOK)
        {
            free(json);
            return false;
        }
        node = vfs_open_no_follow(path);
    }
    if (node == NULL || (node->type & (file_dir | file_symlink)))
    {
        if (node != NULL) vfs_close(node);
        free(json);
        return false;
    }
    vfs_resize(node, 0);
    size_t wrote = vfs_write(node, json, 0, position);
    vfs_close(node);
    free(json);
    return wrote == position;
}

static void migrate_user_settings_after_login(const char *username)
{
    PermissionProfileScope scope(username);

    publish_ui_language(XJ380_LANGUAGE_ZH_CN);

    if (username == NULL || username[0] == '\0') return;

    set_mouse_wheel_reverse(false);

    char json_path[256];
    char legacy_path[256];
    snprintf(json_path, sizeof(json_path), "/users/%s/settings.json", username);
    snprintf(legacy_path, sizeof(legacy_path), "/users/%s/settings.dat", username);

    XJsonDocument existing_document;
    memset(&existing_document, 0, sizeof(existing_document));
    bool json_valid = false;
    bool json_complete = false;
    vfs_node_t json_node = vfs_open_no_follow(json_path);
    if (json_node && (json_node->type & file_symlink))
    {
        vfs_close(json_node);
        settings_apply_input_settings(NULL);
        return;
    }
    if (json_node != NULL && !(json_node->type & file_dir) && json_node->size > 0 && json_node->size <= 65535)
    {
        char *text = (char *)malloc((size_t)json_node->size + 1);
        if (text != NULL && vfs_read(json_node, text, 0, (size_t)json_node->size) == (size_t)json_node->size)
        {
            text[json_node->size] = '\0';
            if (xapi_parseJson(text, &existing_document) == XAPI_JSON_PARSE_OK && existing_document.root != NULL &&
                existing_document.root->type == XAPI_JSON_VALUE_OBJECT)
            {
                json_valid = true;
                XJsonValue *background = xapi_jsonObjectGet(existing_document.root, "background");
                XJsonValue *ctrlmenu_background =
                    xapi_jsonObjectGet(existing_document.root, "ctrlmenu_background");
                XJsonValue *timezone = xapi_jsonObjectGet(existing_document.root, "timezone");
                XJsonValue *language = xapi_jsonObjectGet(existing_document.root, "language");
                json_complete = background != NULL && background->type == XAPI_JSON_VALUE_STRING &&
                                ctrlmenu_background != NULL && ctrlmenu_background->type == XAPI_JSON_VALUE_STRING &&
                                timezone != NULL && timezone->type == XAPI_JSON_VALUE_NUMBER &&
                                language != NULL && language->type == XAPI_JSON_VALUE_NUMBER;
            }
            free(text);
        }
        else if (text != NULL)
        {
            free(text);
        }
    }
    if (json_node != NULL) vfs_close(json_node);

    if (json_valid)
    {
        settings_apply_wheel_reverse(existing_document.root);
        XJsonValue *value = xapi_jsonObjectGet(existing_document.root, "language");
        if (value && value->type == XAPI_JSON_VALUE_NUMBER)
            publish_ui_language(xj380_language_from_number(&value->as.numberValue));
    }

    // Apply once per login, independent of metadata migration and write success.
    // Missing or invalid input keys use defaults without replacing valid values.
    settings_apply_input_settings(json_valid ? existing_document.root : NULL);

    if (json_valid && json_complete && !settings_resources_need_migration(existing_document.root))
    {
        vfs_node_t stale = vfs_open_no_follow(legacy_path);
        if (stale != NULL)
        {
            vfs_delete(stale);
            /* vfs_delete releases the node; do not close it again. */
        }
        xapi_freeJsonDocument(&existing_document);
        return;
    }

    SettingsDataFileFormat legacy;
    memset(&legacy, 0, sizeof(legacy));
    bool have_legacy = false;
    vfs_node_t legacy_node = vfs_open_no_follow(legacy_path);
    if (legacy_node != NULL && !(legacy_node->type & (file_dir | file_symlink)) && legacy_node->size >= sizeof(legacy) &&
        vfs_read(legacy_node, &legacy, 0, sizeof(legacy)) == sizeof(legacy))
        have_legacy = true;
    if (legacy_node != NULL) vfs_close(legacy_node);

    XJsonValue *language = json_valid ? xapi_jsonObjectGet(existing_document.root, "language") : NULL;
    if (have_legacy && (!language || language->type != XAPI_JSON_VALUE_NUMBER))
        publish_ui_language(legacy.Language);

    if (settings_json_write_defaults(username, json_valid ? existing_document.root : NULL,
                                     have_legacy ? &legacy : NULL))
    {
        legacy_node = vfs_open_no_follow(legacy_path);
        if (legacy_node != NULL) vfs_delete(legacy_node);
    }
    xapi_freeJsonDocument(&existing_document);
}

void do_xapi_FlushTime()
{
    const UserInfo *owner = task_effective_user();
    if (owner == NULL) return;
    clock_hour_offset = 8;

    char setfile_path[256];
    memset(setfile_path, 0, 256);
    strcat(setfile_path, "/users/");
    strcat(setfile_path, owner->name);
    strcat(setfile_path, "/settings.json");
    vfs_node_t v = vfs_open(setfile_path);
    if (!v) return;

    if (v->size == 0 || v->size > 65535)
    {
        vfs_close(v);
        return;
    }

    char *json_text = (char *)malloc((size_t)v->size + 1);
    if (json_text == NULL || vfs_read(v, json_text, 0, (size_t)v->size) != (ssize_t)v->size)
    {
        if (json_text != NULL) free(json_text);
        vfs_close(v);
        return;
    }
    json_text[v->size] = '\0';
    vfs_close(v);

    XJsonDocument document;
    memset(&document, 0, sizeof(document));
    if (xapi_parseJson(json_text, &document) == XAPI_JSON_PARSE_OK && document.root != NULL &&
        document.root->type == XAPI_JSON_VALUE_OBJECT)
    {
        XJsonValue *timezone = xapi_jsonObjectGet(document.root, "timezone");
        if (timezone != NULL && timezone->type == XAPI_JSON_VALUE_NUMBER)
            clock_hour_offset = (int)timezone->as.numberValue;
        char session_name[64];
        if (permissions_session_name(session_name, sizeof(session_name)) && !strcmp(session_name, owner->name))
        {
            XJsonValue *language = xapi_jsonObjectGet(document.root, "language");
            publish_ui_language(language && language->type == XAPI_JSON_VALUE_NUMBER ?
                                xj380_language_from_number(&language->as.numberValue) : XJ380_LANGUAGE_ZH_CN);
        }
    }
    xapi_freeJsonDocument(&document);
    free(json_text);

    if (clock_hour_offset < 0)
        clock_hour_offset = 0;
}

static uint64_t taskmgr_process_memory_bytes(pcb_t process, uint64_t thread_count)
{
    if (process == NULL) return 0;

    uint64_t bytes = process->vma_manager.vm_used;
    bytes += thread_count * (BIG_USER_STACK + KERNEL_STACK_SIZE * 2);
    return bytes;
}

static void taskmgr_copy_name(char *dst, const char *src)
{
    if (dst == NULL) return;
    memset(dst, 0, XAPI_TASK_NAME_LEN);
    if (src == NULL) return;
    strncpy(dst, src, XAPI_TASK_NAME_LEN - 1);
}

static uint64_t taskmgr_count_windows(pcb_t process, uint64_t *thread_count)
{
    if (thread_count != NULL) *thread_count = 0;
    if (process == NULL || process->thread_queue == NULL) return 0;

    uint64_t windows = 0;
    spin_lock(&process->thread_queue->lock);
    queue_foreach(process->thread_queue, node)
    {
        tcb_t thread = (tcb_t)node->data;
        if (thread == NULL) continue;
        windows += thread->window_count;
        if (thread_count != NULL) (*thread_count)++;
    }
    spin_unlock(&process->thread_queue->lock);
    return windows;
}

static uint64_t taskmgr_process_runtime_ticks(pcb_t process)
{
    if (process == NULL || process->thread_queue == NULL) return 0;

    uint64_t runtime_ticks = 0;
    spin_lock(&process->thread_queue->lock);
    queue_foreach(process->thread_queue, node)
    {
        tcb_t thread = (tcb_t)node->data;
        if (thread != NULL) runtime_ticks += __atomic_load_n(&thread->runtime_ticks, __ATOMIC_RELAXED);
    }
    spin_unlock(&process->thread_queue->lock);
    return runtime_ticks;
}

static void taskmgr_fill_info(XapiTaskInfo *info, pcb_t process, tcb_t thread, uint64_t thread_count,
                              uint64_t window_count, uint64_t memory_bytes, uint64_t runtime_ticks)
{
    memset(info, 0, sizeof(XapiTaskInfo));
    info->pid            = process->pid;
    info->ppid           = process->ppid;
    info->tid            = thread != NULL ? thread->tid : 0;
    info->cpu_id         = thread != NULL ? thread->cpu_id : 0;
    info->task_level     = thread != NULL ? thread->task_level : process->task_level;
    info->thread_count   = thread_count;
    info->window_count   = window_count;
    info->memory_bytes   = memory_bytes;
    info->cpu_runtime_ticks = runtime_ticks;
    info->process_status = process->status;
    info->thread_status  = thread != NULL ? thread->status : process->status;
    taskmgr_copy_name(info->process_name, process->name);
    taskmgr_copy_name(info->thread_name, thread != NULL ? thread->name : process->name);
}

uint64_t do_xapi_GetTaskList(uint64_t buffer, uint64_t max_count)
{
    if (buffer == 0 || max_count == 0 || pcb_group_queue == NULL) return 0;

    page_directory_t *pagedir = xapi_current_pagedir();
    if (pagedir == NULL) return 0;

    XapiTaskInfo *out     = (XapiTaskInfo *)buffer;
    uint64_t      written = 0;
    bool          copy_fault = false;

    spin_lock(&pcb_group_queue->lock);
    queue_foreach(pcb_group_queue, pnode)
    {
        pcb_t process = (pcb_t)pnode->data;
        if (process == NULL) continue;

        uint64_t thread_count = 0;
        uint64_t window_count = taskmgr_count_windows(process, &thread_count);
        uint64_t memory_bytes = taskmgr_process_memory_bytes(process, thread_count);
        uint64_t runtime_ticks = taskmgr_process_runtime_ticks(process);

        if (process->thread_queue == NULL || thread_count == 0)
        {
            if (written >= max_count) break;
            XapiTaskInfo info;
            taskmgr_fill_info(&info, process, NULL, thread_count, window_count, memory_bytes, runtime_ticks);
            if (!copy_to_user_pagedir(pagedir, &out[written], &info, sizeof(info)))
            {
                copy_fault = true;
                break;
            }
            written++;
            continue;
        }
        if (copy_fault) break;

        spin_lock(&process->thread_queue->lock);
        queue_foreach(process->thread_queue, tnode)
        {
            if (written >= max_count) break;
            tcb_t thread = (tcb_t)tnode->data;
            if (thread == NULL) continue;
            XapiTaskInfo info;
            taskmgr_fill_info(&info, process, thread, thread_count, window_count, memory_bytes, runtime_ticks);
            if (!copy_to_user_pagedir(pagedir, &out[written], &info, sizeof(info)))
            {
                copy_fault = true;
                break;
            }
            written++;
        }
        spin_unlock(&process->thread_queue->lock);

        if (written >= max_count || copy_fault) break;
    }
    spin_unlock(&pcb_group_queue->lock);

    return written;
}

uint64_t do_xapi_KillProcess(uint64_t pid)
{
    if (kernel_group == NULL) return (uint64_t)-ESRCH;

    pcb_t current = get_current_task()->parent_group;
    pcb_t target  = found_pcb((int)pid);
    if (target == NULL || target->status == DEATH || target->status == OUT) return (uint64_t)-ESRCH;
    if (target == kernel_group || target->task_level == TASK_KERNEL_LEVEL) return (uint64_t)-EPERM;
    if (target == current) return (uint64_t)-EPERM;

    return kill_proc_deferred(target, -1) ? 0 : (uint64_t)-ENOMEM;
}

#ifndef OPENXJ380_XTUI_NO_GUI
static void xapi_draw_power_confirm(SHEET *sheet, uint64_t action)
{
    if (sheet == NULL) return;

    const char *title = action == XPOWER_REBOOT ? "确认重启" : "确认关机";
    const char *body  = action == XPOWER_REBOOT ? "系统将立即重启。未保存的数据可能丢失。"
                                                : "系统将立即关闭电源。未保存的数据可能丢失。";

    draw_rect(sht_img, sheet, 0, 0, POWER_CONFIRM_WIDTH - 1, POWER_CONFIRM_HEIGHT - 1, {0xff, 0xff, 0xff, 0xff});
    draw_rect(sht_img, sheet, 0, 0, POWER_CONFIRM_WIDTH - 1, 0, {0x28, 0x78, 0xf0, 0xff});
    draw_rect(sht_img, sheet, 0, POWER_CONFIRM_HEIGHT - 1, POWER_CONFIRM_WIDTH - 1, POWER_CONFIRM_HEIGHT - 1,
              {0xd8, 0xe0, 0xeb, 0xff});
    draw_rect(sht_img, sheet, 0, 0, 0, POWER_CONFIRM_HEIGHT - 1, {0xd8, 0xe0, 0xeb, 0xff});
    draw_rect(sht_img, sheet, POWER_CONFIRM_WIDTH - 1, 0, POWER_CONFIRM_WIDTH - 1, POWER_CONFIRM_HEIGHT - 1,
              {0xd8, 0xe0, 0xeb, 0xff});

    text_draw_in_rect(sheet, title, {0x15, 0x22, 0x35, 0xff}, 24, 16, 372, 34, 16);
    text_draw_in_rect(sheet, body, {0x60, 0x70, 0x85, 0xff}, 24, 52, 372, 24, 11);
    text_draw_in_rect(sheet, "按 Enter 确认，Esc 取消", {0x60, 0x70, 0x85, 0xff}, 24, 78, 372, 20, 10);

    draw_rect(sht_img, sheet, POWER_CONFIRM_OK_X1, POWER_CONFIRM_BTN_Y1, POWER_CONFIRM_OK_X2, POWER_CONFIRM_BTN_Y2,
              {0x28, 0x78, 0xf0, 0xff});
    text_draw_in_rect(sheet, "确认", {0xff, 0xff, 0xff, 0xff}, POWER_CONFIRM_OK_X1, POWER_CONFIRM_BTN_Y1,
                      POWER_CONFIRM_OK_X2 - POWER_CONFIRM_OK_X1, POWER_CONFIRM_BTN_Y2 - POWER_CONFIRM_BTN_Y1,
                      10, false, true);

    draw_rect(sht_img, sheet, POWER_CONFIRM_OK_X2 + 12, POWER_CONFIRM_BTN_Y1, POWER_CONFIRM_OK_X2 + 102,
              POWER_CONFIRM_BTN_Y2, {0xee, 0xf2, 0xf7, 0xff});
    text_draw_in_rect(sheet, "取消", {0x15, 0x22, 0x35, 0xff}, POWER_CONFIRM_OK_X2 + 12,
                      POWER_CONFIRM_BTN_Y1, 90, POWER_CONFIRM_BTN_Y2 - POWER_CONFIRM_BTN_Y1, 10, false, true);
}

static bool xapi_confirm_power_action(uint64_t action)
{
    if (sht_img == NULL) return false;

    uint32_t x = 0;
    uint32_t y = 0;
    if (sht_img->scrx > POWER_CONFIRM_WIDTH) x = (sht_img->scrx - POWER_CONFIRM_WIDTH) / 2;
    if (sht_img->scry > POWER_CONFIRM_HEIGHT) y = (sht_img->scry - POWER_CONFIRM_HEIGHT) / 2;

    SHEET *confirm_sheet = NULL;
    if (!create_sheet(sht_img, x, y, POWER_CONFIRM_WIDTH, POWER_CONFIRM_HEIGHT, TopWindowSheetType, 32765,
                      &confirm_sheet))
    {
        return false;
    }

    SHEET *previous_focus = ms_dec.sht_now;
    ms_dec.sht_now       = confirm_sheet;

    xapi_draw_power_confirm(confirm_sheet, action);
    refresh_part_sheet(sht_img, x, y, x + POWER_CONFIRM_WIDTH, y + POWER_CONFIRM_HEIGHT);

    bool confirmed = false;
    open_interrupt;
    while (true)
    {
        uint8_t key = get_keyboard_input();
        if (key == SCANCODE_ENTER || key == CHARACTER_ENTER || key == KEY_ENTER)
        {
            confirmed = true;
            break;
        }
        if (key == 1 || key == KEY_ESC)
        {
            break;
        }
        scheduler_sleep_ns(XAPI_WAIT_POLL_NS);
    }
    close_interrupt;

    if (ms_dec.sht_now == confirm_sheet) ms_dec.sht_now = previous_focus;
    delete_sheet(sht_img, confirm_sheet);
    refresh_part_sheet(sht_img, x, y, x + POWER_CONFIRM_WIDTH, y + POWER_CONFIRM_HEIGHT);
    return confirmed;
}

uint64_t do_xapi_PowerAction(uint64_t action)
{
    if (EFI_ST == NULL || EFI_BC == NULL) return (uint64_t)-ENODEV;

    if (action == XPOWER_REBOOT)
    {
        if (!xapi_confirm_power_action(action)) return (uint64_t)-EINTR;
        power_reboot(EFI_ST, EFI_BC);
    }
    if (action == XPOWER_SHUTDOWN)
    {
        if (!xapi_confirm_power_action(action)) return (uint64_t)-EINTR;
        power_shutdown(EFI_ST, EFI_BC);
    }

    return (uint64_t)-EINVAL;
}
#endif

void user_auth_session_started()
{
    highlight_notice_reset_session();
    clipboard_reset_session();
    if (current_user) migrate_user_settings_after_login(current_user->name);
}
