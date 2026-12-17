// Product WSOD: all fatal work is static, bounded and independent of GUI/VFS locks.
#include "../../OpenXJ380/kernel/build_settings.h"
#include "glyphs.h"
#include "report.h"
#include <efi/fbc.h>
#include <errno.h>
#include <fs/vfs/vfs.h>
#include <ioctl.h>
#include <krlibc.h>
#include <proto.hpp>
#include <rtc.h>
#include <task/scheduler.h>
#include <wsod.h>
#include <wsod_product.h>
#include <wsod_storage.h>

namespace {
constexpr unsigned log_slots = 512, log_chunk = 128;
struct LogChunk
{
    unsigned busy;
    uint64_t sequence;
    unsigned length;
    char     bytes[log_chunk];
};
LogChunk       logs[log_slots];
uint64_t       log_sequence, log_lost;
bool           frozen, storage_ready;
WsodFileMap    file_map;
WsodDiskTarget disk_target;
alignas(4096) char report[WSOD_REPORT_BYTES];
alignas(512) wsod_report::Envelope envelope;
char                     error_text[96];
const char               pending_path[] = "/system/wsod/.pending";
const FrameBufferConfig *screen;

void put_pixel(int x, int y, unsigned shade)
{
    if (!screen || x < 0 || y < 0 || unsigned(x) >= screen->horizontal_resolution ||
        unsigned(y) >= screen->vertical_resolution)
        return;
    volatile unsigned char *p = screen->frame_buffer + (uint64_t(y) * screen->pixels_per_scan_line + x) * 4;
    // White/black/grey are independent of the RGB/BGR channel order.
    p[0] = p[1] = p[2] = shade;
}

uint32_t next_code(const char *&s)
{
    uint32_t code = (unsigned char)*s++;
    if (code < 128) return code;
    unsigned extra  = code < 224 ? 1 : code < 240 ? 2 : 3;
    code           &= (1U << (6 - extra)) - 1;
    for (unsigned i = 0; i < extra; ++i)
    {
        if (!*s || ((unsigned char)*s & 0xc0) != 0x80) return '?';
        code = (code << 6) | ((unsigned char)*s++ & 63);
    }
    return code;
}

const wsod_ui::Glyph &glyph(uint32_t code)
{
    for (const auto &g : wsod_ui::glyphs)
        if (g.code == code) return g;
    return wsod_ui::glyphs['?' - 32];
}

int text_width(const char *s, int size)
{
    int result = 0;
    while (*s)
        result += glyph(next_code(s)).advance * size / 32;
    return result;
}

void draw_text(int x, int baseline, const char *s, int size, unsigned shade = 0)
{
    while (*s)
    {
        const auto &g     = glyph(next_code(s));
        int         width = (g.width * size + 31) / 32, height = (g.height * size + 31) / 32;
        for (int y = 0; y < height; ++y)
            for (int column = 0; column < width; ++column)
            {
                unsigned index = g.offset + (y * 32 / size) * g.width + column * 32 / size;
                unsigned alpha = (wsod_ui::pixels[index / 2] >> ((index & 1) * 4)) & 15;
                put_pixel(x + g.left * size / 32 + column, baseline - g.top * size / 32 + y,
                          255 - (255 - shade) * alpha / 15);
            }
        x += g.advance * size / 32;
    }
}

int scaled(int value)
{
    return int(uint64_t(value) * screen->vertical_resolution / 1080);
}

void draw_screen(const char *status)
{
    screen = fbc_addr;
    if (!screen || !screen->frame_buffer || !screen->horizontal_resolution || !screen->vertical_resolution ||
        screen->pixels_per_scan_line < screen->horizontal_resolution)
        return;
    // Reject arithmetic overflow/malformed geometry before touching video RAM.
    if (screen->horizontal_resolution > 16384 || screen->vertical_resolution > 16384) return;
    for (unsigned y = 0; y < screen->vertical_resolution; ++y)
        for (unsigned x = 0; x < screen->horizontal_resolution; ++x)
            put_pixel(x, y, 255);
    unsigned width      = screen->horizontal_resolution;
    int      margin     = int(uint64_t(width) * 90 / 1920);
    int      brand_size = scaled(48);
    if (brand_size < 12) brand_size = 12;
    const char *brand = "XINGJI INTERACTIVE SOFTWARE";
    draw_text((int(width) - text_width(brand, brand_size)) / 2, scaled(96), brand, brand_size, 220);
    // A code-drawn warning triangle: no image decoder or resource loading.
    int center = margin + scaled(90), top = scaled(260), bottom = scaled(410), half = scaled(90);
    int stroke = scaled(13);
    if (stroke < 2) stroke = 2;
    for (int y = top; y <= bottom; ++y)
    {
        int extent = half * (y - top) / (bottom - top + 1);
        for (int x = -extent; x <= extent; ++x)
            if (y > bottom - stroke || x < -extent + stroke || x > extent - stroke) put_pixel(center + x, y, 0);
    }
    draw_text(center - scaled(13), scaled(377), "!", scaled(86));
    int title_size = scaled(68);
    if (title_size < 16) title_size = 16;
    const char *title = "XJ380 似乎遇到了不可恢复的问题";
    while (title_size > 12 && text_width(title, title_size) > int(width) - margin * 2)
        --title_size;
    draw_text(margin, scaled(530), title, title_size);
    int detail_size = scaled(48);
    if (detail_size < 12) detail_size = 12;
    draw_text(margin, scaled(607), "错误代码：", detail_size);
    int code_x    = margin + text_width("错误代码：", detail_size);
    int code_size = detail_size;
    while (code_size > 10 && code_x + text_width(error_text, code_size) > int(width) - margin)
        --code_size;
    draw_text(code_x, scaled(607), error_text, code_size);
    int footer_size = scaled(34);
    if (footer_size < 10) footer_size = 10;
    draw_text(margin, scaled(955), "更多信息请访问：", footer_size);
    draw_text(margin, scaled(1000), "https://xingjisoft.com/os/xj380/error", footer_size);
    int status_size = scaled(32);
    if (status_size < 10) status_size = 10;
    int status_width = text_width(status, status_size);
    if (status_width < int(width) / 2)
        draw_text(int(width) - margin - status_width, scaled(1000), status, status_size);
    else
        draw_text(margin, scaled(1050), status, status_size);
    asm volatile("mfence" : : : "memory");
}

uint8_t rtc_byte(uint8_t index)
{
    outb(0x70, index); // Peers are stopped; do not take the ordinary CMOS lock.
    return inb(0x71);
}

void timestamp(char *out)
{
    // Zero identifies an unavailable RTC, without inventing a real date.
    for (unsigned i = 0; i < 14; ++i)
        out[i] = '0';
    out[14] = 0;
    for (unsigned attempt = 0; attempt < 4; ++attempt)
    {
        if (rtc_byte(0x0a) & 128) continue;
        unsigned second = rtc_byte(0), minute = rtc_byte(2), hour = rtc_byte(4);
        unsigned day = rtc_byte(7), month = rtc_byte(8), year = rtc_byte(9), century = rtc_byte(0x32);
        unsigned mode = rtc_byte(0x0b);
        if (second != rtc_byte(0) || (rtc_byte(0x0a) & 128)) continue;
        bool pm      = hour & 128;
        hour        &= 127;
        auto binary  = [mode](unsigned n) { return mode & 4 ? n : (n & 15) + (n >> 4) * 10; };
        second       = binary(second);
        minute       = binary(minute);
        hour         = binary(hour);
        day          = binary(day);
        month        = binary(month);
        year         = binary(year);
        century      = binary(century);
        if (!(mode & 2)) hour = hour % 12 + (pm ? 12 : 0);
        if (century < 19 || century > 99) century = year < 70 ? 20 : 19;
        year += century * 100;
        if (year < 1970 || year > 9999 || !month || month > 12 || !day || day > 31 || hour > 23 || minute > 59 ||
            second > 59)
            return;
        // Store the hardware RTC date. Its timezone is recorded explicitly in
        // the report; no scheduler-dependent clock/timezone helper is used.
        unsigned values[] = {year / 100, year % 100, month, day, hour, minute, second};
        for (unsigned i = 0; i < 7; ++i)
        {
            out[2 * i]     = '0' + values[i] / 10;
            out[2 * i + 1] = '0' + values[i] % 10;
        }
        return;
    }
}

void bytes(wsod_report::Writer &out, const unsigned char *data, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
    {
        out.byte("0123456789abcdef"[data[i] >> 4]);
        out.byte("0123456789abcdef"[data[i] & 15]);
        out.byte((i & 15) == 15 ? '\n' : ' ');
    }
    if (count & 15) out.byte('\n');
}

void serialize(wsod_report::Writer &out, bool stopped)
{
    out.text("XJ380 WSOD REPORT v1\nOS=" CONFIG_OS_VERSION "\nKernel=" CONFIG_KN_VERSION "\n");
    out.text("error=");
    out.text(error_text);
    out.text("\nRTC=");
    out.text(envelope.stamp);
    out.text(" (hardware RTC; timezone not inferred)\n");
    out.text("all_cpus_stopped=");
    out.number(stopped);
    out.text("\nonline_cpus=");
    out.number(wsod_online_cpus());
    out.text("\nowner_cpu=");
    out.number(wsod_owner_index());
    out.text("\nstorage_armed=");
    out.number(__atomic_load_n(&storage_ready, __ATOMIC_ACQUIRE));
    out.text("\nNo task cleanup or filesystem operation runs in fatal mode.\n");
    const WsodCpuState *states = wsod_cpu_states();
    for (unsigned i = 0; i < MAX_CPU_NUM; ++i)
    {
        const auto &s = states[i];
        if (__atomic_load_n(&s.captured, __ATOMIC_ACQUIRE) != 2) continue;
        out.text("\n[CPU ");
        out.number(i);
        out.text("]\n");
        out.field("lapic", s.lapic);
        out.field("pid", s.pid);
        out.field("tid", s.tid);
        out.field("task_address", s.task_address);
        out.field("preemption_depth", s.preemption_depth);
        out.text("process=");
        out.text(s.process_name);
        out.text("\nthread=");
        out.text(s.thread_name);
        out.text("\n");
        if (s.has_regs)
        {
#define REG(name) out.field(#name, s.regs.name)
            REG(r15);
            REG(r14);
            REG(r13);
            REG(r12);
            REG(r11);
            REG(r10);
            REG(r9);
            REG(r8);
            REG(rdi);
            REG(rsi);
            REG(rbp);
            REG(rbx);
            REG(rdx);
            REG(rcx);
            REG(rax);
            REG(rip);
            REG(rsp);
            REG(rflags);
            REG(cs);
            REG(ss);
            REG(ds);
            REG(es);
            REG(errcode);
            REG(func);
#undef REG
        }
        else
            out.text("exception_registers=unavailable (no-register hook)\n");
#define FIELD(name) out.field(#name, s.name)
        FIELD(cr0);
        FIELD(cr2);
        FIELD(cr3);
        FIELD(cr4);
        FIELD(fs);
        FIELD(gs);
        FIELD(tr);
        FIELD(fs_base);
        FIELD(gs_base);
        FIELD(kernel_gs_base);
        FIELD(efer);
#undef FIELD
        out.text("debug_registers=unavailable (avoid DR7.GD recursive #DB)\n");
        if (s.has_fxsave)
        {
            out.text("FXSAVE64 (x87/MMX/MXCSR/XMM):\n");
            bytes(out, s.fxsave, 512);
        }
        // Only the owner is still in its original address space. Remote frame
        // values remain useful, but reading them through this CR3 would lie.
        if (i == wsod_owner_index() && s.has_regs)
        {
            unsigned char data[128];
            out.text("instruction_bytes:\n");
            if (wsod_read_memory(s.regs.rip, data, 32))
                bytes(out, data, 32);
            else
                out.text("unavailable\n");
            out.text("stack_bytes:\n");
            if (wsod_read_memory(s.regs.rsp, data, sizeof(data)))
                bytes(out, data, sizeof(data));
            else
                out.text("unavailable\n");
            out.text("frame_chain (bounded, mapped, monotonic):\n");
            uint64_t frame = s.regs.rbp;
            for (unsigned depth = 0; depth < 16; ++depth)
            {
                uint64_t pair[2];
                if ((frame & 7) || frame < s.regs.rsp || frame - s.regs.rsp > 1024 * 1024 ||
                    !wsod_read_memory(frame, pair, sizeof(pair)))
                    break;
                out.field("return_address", pair[1]);
                if (pair[0] <= frame) break;
                frame = pair[0];
            }
        }
    }
    out.text("\n[recent logs: bounded chunks in reservation order]\n");
    uint64_t end   = __atomic_load_n(&log_sequence, __ATOMIC_ACQUIRE);
    uint64_t start = end > log_slots ? end - log_slots : 0;
    out.text("overwritten_chunks=");
    out.number(start);
    out.text("\ndropped_chunks=");
    out.number(log_lost);
    out.text("\n");
    for (uint64_t sequence = start; sequence < end; ++sequence)
    {
        const auto &chunk = logs[sequence % log_slots];
        if (__atomic_load_n(&chunk.busy, __ATOMIC_ACQUIRE) || chunk.sequence != sequence) continue;
        for (unsigned i = 0; i < chunk.length; ++i)
            out.byte(chunk.bytes[i]);
    }
    out.text("\n[end report]\n");
    out.finish();
}

int persist(unsigned size)
{
    if (!__atomic_load_n(&storage_ready, __ATOMIC_ACQUIRE)) return -ENODEV;
    wsod_report::Envelope invalid = {};
    int                   error   = wsod_disk_write(&disk_target, file_map.sectors[0], &invalid, 1);
    // Invalidate any prior commit before payload writes. Arming requires the
    // prior report to have been recovered and synced, so nothing is overwritten.
    if (!error) error = wsod_disk_flush(&disk_target);
    unsigned sectors = (size + 511) / 512;
    for (unsigned i = 0; !error && i < sectors;)
    {
        unsigned count = 1;
        while (count < 8 && i + count < sectors && file_map.sectors[1 + i + count] == file_map.sectors[1 + i] + count)
            ++count;
        error  = wsod_disk_write(&disk_target, file_map.sectors[1 + i], report + i * 512, count);
        i     += count;
    }
    if (!error) error = wsod_disk_flush(&disk_target);
    if (!error) error = wsod_disk_write(&disk_target, file_map.sectors[0], &envelope, 1);
    if (!error) error = wsod_disk_flush(&disk_target);
    return error;
}

[[noreturn]] void fatal(const char *error, X64_REGS *regs)
{
    if (!wsod_begin(regs)) wsod_halt();
    __atomic_store_n(&frozen, true, __ATOMIC_RELEASE);
    bool stopped = wsod_stop_other_cpus();
    // Bounded safe error-code copy; the original pointer may itself be invalid.
    for (unsigned i = 0; i + 1 < sizeof(error_text); ++i)
    {
        char c;
        if (!error || !wsod_read_memory((uint64_t)error + i, &c, 1) || !c) break;
        error_text[i] = c >= 32 && c < 127 ? c : '?';
    }
    if (!error_text[0]) memcpy(error_text, "UNKNOWN_ERROR", sizeof("UNKNOWN_ERROR"));
    draw_screen("正在收集故障信息");
    timestamp(envelope.stamp);
    wsod_report::Writer out{report, sizeof(report)};
    serialize(out, stopped);
    memcpy(envelope.magic, "XJ380-WSOD-v1", sizeof("XJ380-WSOD-v1"));
    envelope.version  = 1;
    envelope.length   = out.size;
    envelope.checksum = wsod_report::checksum(report, out.size);
    int result        = stopped ? persist(out.size) : -EBUSY;
    draw_screen(result ? "无法写入崩溃信息，请记录错误代码。" : "崩溃信息已保存，请关闭计算机电源。");
    // Emergency serial never reenters GUI/observer callbacks or its FIFO locks.
    write_serial_fmt("WSOD error=%s owner=%u cpus=%u stopped=%u persist=%d bytes=%u RTC=%s\n", error_text,
                     wsod_owner_index(), wsod_online_cpus(), unsigned(stopped), result, out.size, envelope.stamp);
    // Also preserve a readable external transcript if the disk is unavailable.
    for (unsigned offset = 0; offset < out.size; offset += 128)
    {
        char     chunk[129];
        unsigned count = out.size - offset;
        if (count > 128) count = 128;
        memcpy(chunk, report + offset, count);
        chunk[count] = 0;
        write_serial_string(chunk);
    }
    write_serial_string("WSOD HALTED\n");
    wsod_halt();
}

bool sync_file(vfs_node_t node)
{
    int error = vfs_ioctl(node, IOBLKSYNC, nullptr);
    if (error == -EOPNOTSUPP) error = 0; // FAT writes f_sync and disk CTRL_SYNC.
    return error == 0;
}

bool replay(vfs_node_t pending)
{
    if (vfs_read(pending, &envelope, 0, sizeof(envelope)) != sizeof(envelope)) return false;
    bool empty = true;
    for (unsigned i = 0; i < sizeof(envelope); ++i)
        if (((unsigned char *)&envelope)[i]) empty = false;
    if (empty) return true;
    if (!envelope.length || envelope.length > sizeof(report) ||
        vfs_read(pending, report, 512, envelope.length) != envelope.length || !wsod_report::valid(envelope, report))
    {
        write_serial_string("WSOD recovery: invalid/incomplete pending report retained; capture not armed\n");
        return false;
    }
    char path[96];
    // Never overwrite a prior second's report. A suffix is used only for a
    // duplicate timestamp or an unavailable RTC (SB00000000000000).
    for (unsigned duplicate = 0; duplicate < 1000; ++duplicate)
    {
        if (!duplicate)
            snprintf(path, sizeof(path), "/system/wsod/SB%s.bdl", envelope.stamp);
        else
            snprintf(path, sizeof(path), "/system/wsod/SB%s-%03u.bdl", envelope.stamp, duplicate);
        vfs_node_t existing = vfs_open(path);
        if (existing)
        {
            vfs_close(existing);
            continue;
        }
        if (vfs_mkfile_mode(path, 0600, 0, 0)) return false;
        vfs_node_t output = vfs_open(path);
        if (!output) return false;
        bool ok = vfs_write(output, report, 0, envelope.length) == envelope.length && sync_file(output);
        vfs_close(output);
        if (!ok) return false;
        // Keep pending committed until the complete final file has been synced.
        write_serial_fmt("WSOD recovered: %s bytes=%u\n", path, envelope.length);
        memset(&envelope, 0, sizeof(envelope));
        return vfs_write(pending, &envelope, 0, sizeof(envelope)) == sizeof(envelope) && sync_file(pending);
    }
    return false;
}

void prepare(void *)
{
    vfs_node_t directory = vfs_open("/system/wsod");
    if (!directory)
    {
        if (vfs_mkdir_mode("/system/wsod", 0700, 0, 0))
        {
            write_serial_fmt("WSOD preparation: directory failed error=%d\n", vfs_last_error());
            return;
        }
    }
    else
        vfs_close(directory);
    vfs_node_t pending = vfs_open_no_follow(pending_path);
    if (!pending)
    {
        if (vfs_mkfile_mode(pending_path, 0600, 0, 0))
        {
            write_serial_fmt("WSOD preparation: pending create failed error=%d\n", vfs_last_error());
            return;
        }
        pending = vfs_open_no_follow(pending_path);
    }
    if (!pending)
    {
        write_serial_fmt("WSOD preparation: pending open failed error=%d\n", vfs_last_error());
        return;
    }
    int pin_error = vfs_wsod_pin(pending);
    if (pin_error)
    {
        write_serial_fmt("WSOD preparation: pending pin failed=%d\n", pin_error);
        vfs_close(pending);
        return;
    }
    // The reference now belongs permanently to VFS, including failure paths.
    // An interrupted preparer cannot leave the extent map mutable or dangling.
    struct SealOnExit
    {
        ~SealOnExit()
        {
            vfs_wsod_seal();
        }
    } seal;
    if (pending->size && pending->size != WSOD_FILE_SECTORS * 512ULL)
    {
        write_serial_string("WSOD: unexpected pending file size; preserved\n");
        return;
    }
    if (pending->size && !replay(pending)) { return; }
    if (!pending->size)
    {
        // Provision each byte in normal task context, so ext4 holes/unwritten
        // extents and FAT chain growth are complete before the map is captured.
        memset(report, 0, sizeof(report));
        for (unsigned offset = 0; offset < WSOD_FILE_SECTORS * 512; offset += 4096)
        {
            unsigned count = WSOD_FILE_SECTORS * 512 - offset;
            if (count > 4096) count = 4096;
            size_t written = vfs_write(pending, report, offset, count);
            if (written != count)
            {
                write_serial_fmt("WSOD preparation: allocation failed offset=%u bytes=%llu error=%d\n", offset,
                                 (uint64_t)written, vfs_last_error());
                return;
            }
        }
    }
    int error = fatfs_wsod_map(pending, &file_map);
    if (error == -EOPNOTSUPP) error = ext4fs_wsod_map(pending, &file_map);
    if (!error) error = block_access_require_flush(file_map.extent);
    if (!error) error = wsod_disk_prepare(file_map.extent, &disk_target);
    if (error)
    {
        write_serial_fmt("WSOD storage unavailable: %d (serial fallback active)\n", error);
        return;
    }
    memset(report, 0, sizeof(report));
    memset(&envelope, 0, sizeof(envelope));
    vfs_wsod_seal();
    __atomic_store_n(&storage_ready, true, __ATOMIC_RELEASE);
    write_serial_string("WSOD storage armed: /system/wsod/.pending; next boot exports SB timestamp .bdl\n");
}
} // namespace

extern "C" void serial_crash_record(const char *data, size_t length)
{
    if (__atomic_load_n(&frozen, __ATOMIC_ACQUIRE)) return;
    while (length)
    {
        uint64_t sequence = __atomic_fetch_add(&log_sequence, 1ULL, __ATOMIC_RELAXED);
        auto    &chunk    = logs[sequence % log_slots];
        unsigned count    = length > log_chunk ? log_chunk : unsigned(length);
        if (!__atomic_exchange_n(&chunk.busy, 1U, __ATOMIC_ACQUIRE))
        {
            memcpy(chunk.bytes, data, count);
            chunk.length   = count;
            chunk.sequence = sequence;
            __atomic_store_n(&chunk.busy, 0U, __ATOMIC_RELEASE);
        }
        else
            __atomic_fetch_add(&log_lost, 1ULL, __ATOMIC_RELAXED);
        data   += count;
        length -= count;
    }
}

void process_wsod(const char *error, X64_REGS *regs)
{
    fatal(error, regs);
}
void process_wsod_without_regs(const char *error)
{
    fatal(error, nullptr);
}

bool xj380_wsod_start()
{
    return (int64_t)create_kernel_thread((void *)prepare, nullptr, (char *)"WSOD_PREPARE", nullptr) >= 0;
}

bool xj380_wsod_ready()
{
    return __atomic_load_n(&storage_ready, __ATOMIC_ACQUIRE);
}
