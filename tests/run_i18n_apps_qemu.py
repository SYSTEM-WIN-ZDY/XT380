#!/usr/bin/env python3
"""Inspect production applications with each supported locale in an owned VM."""
import argparse
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import time

from run_app_text_audit import ROOT, run, compile_object, snapshot_link, ninja_command, stage
from run_i18n_gui_qemu import GuiGuest

APPS = [
    ("calc", "/apps/builtin/calc/calc.elf"),
    ("calendar", "/apps/system/calendar/calendar.elf"),
    ("alarmclock", "/apps/builtin/alarmclock/alarmclock.elf"),
    ("taskmgr", "/apps/system/taskmgr/taskmgr.elf"),
    ("texter", "/apps/builtin/texter/texter.elf"),
    ("shell", "/apps/system/shell/shell.elf"),
    ("xarchive", "/apps/system/xarchive/xarchive.elf"),
    ("gallery", "/apps/builtin/gallery/gallery.elf"),
    ("picturer", "/apps/builtin/picturer/picturer.elf"),
    ("xphoton", "/apps/builtin/xphoton/xphoton.elf"),
    ("browser", "/apps/builtin/browser/browser.elf"),
    ("permission-demo", "/apps/permission-demo/permission-demo.elf"),
    ("helloworld", "/apps/builtin/helloworld/helloworld.elf"),
    ("layout", "/apps/builtin/layout/layout.elf"),
    ("duckchat", "/apps/builtin/duckchat/duckchat.elf"),
    ("installer", "/apps/installer/installer.elf"),
    ("fmanager", "/apps/system/fmanager/fmanager.elf"),
    ("ctrlmenu", "/apps/system/ctrlmenu/ctrlmenu.elf"),
    ("launcher", "/apps/system/launcher/launcher.elf"),
    ("elfrun", "/apps/system/elfrun/elfrun.elf"),
    ("xjver", "/apps/system/xjver/xjver.elf"),
    ("netcfg", "/apps/system/netcfg/netcfg.elf"),
    ("pinyin_settings", "/apps/xingji-pinyin/settings.elf"),
    ("filedlg", "/apps/system/filedlg/filedlg.elf"),
    ("chat", "/apps/chat/chat.elf"),
    ("animation-demo", "/apps/animation-demo/animation-demo.elf"),
    ("highlight-demo", "/apps/highlight-demo/highlight-demo.elf"),
    ("cp537", "/apps/cp537/cp537.elf"),
    ("xmlviewer", "/apps/builtin/xmlviewer/xmlviewer.elf"),
    ("snippingtool", "/apps/system/snippingtool/snippingtool.elf"),
]
LANGUAGES = ("zh_CN", "en_US", "zh_MS", "zh_TW", "ja_JP", "fr", "de")
EXAMPLES = {"helloworld": "stardust_helloworld.title", "layout": "stardust_layout.title",
            "duckchat": "stardust_duckchat.connect_title"}


class AppsGuest(GuiGuest):
    def serial(self):
        # UART records may be dropped during normal startup. The controlled
        # probe fsyncs an append-only result in its own application directory;
        # the host only reads it and accepts complete newline-delimited records.
        result = subprocess.run(["mtype", "-i", self.image_spec,
                                 "::/apps/system/login/i18n-progress.log"], capture_output=True, text=True)
        progress = result.stdout if result.returncode == 0 else ""
        if progress and progress != getattr(self, "last_progress", ""):
            (self.evidence / "progress.log").write_text(progress)
            self.last_progress = progress
        return super().serial() + "\n" + progress


def build_probe(work, applications, language):
    items = ",\n".join('{"' + name + '", "' + path + '"}' for name, path in applications)
    source = work / "apps.cpp"
    source.write_text(r'''#include <x3api.h>
#include <xi18n.h>
#include <fcntl.h>
#include <unistd.h>
struct Application { const char *name, *path; };
static const Application applications[] = {
''' + items + r'''
};
static void publish(const char *message)
{
    xapi_OutputSerial((char *)message);
    int fd = open("/apps/system/login/i18n-progress.log", O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return;
    size_t bytes = strlen(message), position = 0;
    while (position < bytes)
    {
        ssize_t count = write(fd, message + position, bytes - position);
        if (count <= 0) break;
        position += (size_t)count;
    }
    fsync(fd);
    close(fd);
}
static UINT64 windows(UINT64 pid)
{
    static XapiTaskInfo tasks[256];
    memset(tasks, 0, sizeof(tasks));
    UINT64 count = xapi_GetTaskList(tasks, 256), result = 0;
    if (count > 256) return 0;
    for (UINT64 i = 0; i < count; ++i)
        if (tasks[i].pid == pid) result += tasks[i].window_count;
    return result;
}
int main(int, char **, char **)
{
    INT64 auth = (INT64)xapi_UserLogin((char *)"audituser", (char *)"FontAudit123");
    if (auth || xapi_GetLanguage() != EXPECTED_LANGUAGE) { xapi_OutputSerial((char *)"I18N_APPS FAIL authentication/language\n"); return 1; }
    // Authentication publishes readiness before the graphics worker finishes
    // creating the desktop. Wait for that fixture boundary before app input,
    // as the ordinary GUI user does; do not race the login replacement itself.
    bool desktop = false, dock = false;
    for (unsigned attempt = 0; attempt < 300 && !(desktop && dock); ++attempt)
    {
        XapiTaskInfo tasks[128];
        memset(tasks, 0, sizeof(tasks));
        UINT64 count = xapi_GetTaskList(tasks, 128);
        if (count <= 128)
            for (UINT64 i = 0; i < count; ++i)
            {
                if (!strcmp(tasks[i].process_name, "desktop") && tasks[i].window_count) desktop = true;
                if (!strcmp(tasks[i].process_name, "dock") && tasks[i].window_count) dock = true;
            }
        xapi_Sleep(100);
    }
    if (!(desktop && dock)) { xapi_OutputSerial((char *)"I18N_APPS FAIL desktop readiness\n"); return 1; }
    unsigned sequence = 0;
    for (const Application &app : applications)
    {
        char launching[128];
        snprintf(launching, sizeof(launching), "I18N_LAUNCH %s\n", app.name);
        publish(launching);
        char *args[] = {NULL};
        INT64 pid = (INT64)xapi_RunArgs((char *)app.path, args);
        UINT64 count = 0;
        for (unsigned attempt = 0; pid > 0 && attempt < 300 && !count; ++attempt)
        {
            xapi_Sleep(100);
            count = windows(pid);
        }
        char message[192];
        snprintf(message, sizeof(message), "I18N_APP {\"name\":\"%s\",\"pid\":%lld,\"windows\":%llu,\"language\":%d}\n",
                 app.name, (long long)pid, (unsigned long long)count, xapi_GetLanguage());
        publish(message);
        // The host acknowledges a completed capture in a preallocated data
        // sector. It never changes mounted FAT metadata or production files.
        bool captured = false;
        for (unsigned attempt = 0; attempt < 2400 && !captured; ++attempt)
        {
            // FatFS has a drive-wide read-ahead cache. Syncing this separate
            // owned file makes the next acknowledgement read reach the disk.
            int heartbeat = open("/apps/system/login/i18n-heartbeat.bin", O_WRONLY);
            if (heartbeat >= 0)
            {
                write(heartbeat, &attempt, sizeof(attempt));
                fsync(heartbeat);
                close(heartbeat);
            }
            unsigned acknowledged = 0;
            int fd = open("/apps/system/login/i18n-continue.bin", O_RDONLY);
            if (fd >= 0)
            {
                // Also replace the persistent FatFS file object's sector
                // buffer before reading the host-owned first sector again.
                char padding;
                lseek(fd, 512, SEEK_SET);
                read(fd, &padding, 1);
                lseek(fd, 0, SEEK_SET);
                ssize_t length = read(fd, &acknowledged, sizeof(acknowledged));
                close(fd);
                captured = length == sizeof(acknowledged) && acknowledged == sequence + 1;
            }
            if (!captured) xapi_Sleep(50);
        }
        if (!captured) { publish("I18N_APPS FAIL capture acknowledgement\n"); return 1; }
        ++sequence;
        if (pid > 0) xapi_KillProcess(pid);
        xapi_Sleep(200);
    }
    publish("I18N_APPS DONE\n");
    while (true) xapi_Sleep(1000);
}
'''.replace("EXPECTED_LANGUAGE", str(language)))
    compile_object(source, work / "apps.o")
    command = snapshot_link(ninja_command("out/login.elf"), work)
    for index, argument in enumerate(command):
        if argument.endswith("/out/login/login.o"):
            command[index] = str(work / "apps.o")
    command[command.index("-o") + 1] = str(work / "apps.elf")
    run(*command)
    return work / "apps.elf"


def records(text):
    complete = []
    for line in text.split("\n")[:-1]:
        if "I18N_APP " not in line:
            continue
        try:
            complete.append(json.loads(line.split("I18N_APP ", 1)[1]))
        except json.JSONDecodeError:
            # Never accept a truncated UART record as a successful handshake;
            # the independently flushed application result supplies the record.
            continue
    return complete


def observed_example(work, name):
    source = work / (name + "-lookup.cpp")
    source.write_text('#define I18N_EXAMPLE_KEY "' + EXAMPLES[name] + '"\n' +
                      (ROOT / "tests/i18n_example_lookup_probe.cpp").read_text())
    observer = work / (name + "-lookup.o")
    compile_object(source, observer)
    target = "frameworks/StardustUI/examples/" + name + "/build/xj380/" + name + ".elf"
    command = snapshot_link(ninja_command(target), work)
    output = work / (name + "-observed.elf")
    command[command.index("-o") + 1] = str(output)
    run(*command, observer, "--wrap=xapi_Translate")
    return output


def prepare_acknowledgement(image, work):
    """Locate one owned, preallocated FAT32 data sector before starting QEMU."""
    assert image.parent == work and image.name == "system.img"
    path = work / "continue.bin"
    path.write_bytes(bytes(1024))
    spec = str(image) + "@@1048576"
    name = "::/apps/system/login/i18n-continue.bin"
    run("mcopy", "-o", "-i", spec, path, name)
    run("mcopy", "-o", "-i", spec, path, "::/apps/system/login/i18n-heartbeat.bin")
    chain = subprocess.check_output(["mshowfat", "-i", spec, name], text=True)
    match = re.search(r"<(\d+)(?:-\d+)?>", chain)
    assert match, chain
    cluster = int(match[1])
    with image.open("rb") as disk:
        disk.seek(1048576)
        boot = disk.read(512)
        sector_size = struct.unpack_from("<H", boot, 11)[0]
        cluster_sectors = boot[13]
        reserved = struct.unpack_from("<H", boot, 14)[0]
        fat_sectors = struct.unpack_from("<I", boot, 36)[0]
        assert sector_size == 512 and cluster_sectors and cluster >= 2 and fat_sectors
        data_sector = reserved + boot[16] * fat_sectors
        offset = 1048576 + (data_sector + (cluster - 2) * cluster_sectors) * sector_size
        assert offset + sector_size <= image.stat().st_size
        disk.seek(offset)
        assert disk.read(512) == bytes(512)
    return offset


def main():
    os.environ["PATH"] = str(ROOT) + os.pathsep + os.environ.get("PATH", "")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--apps", nargs="+", choices=[name for name, _ in APPS])
    parser.add_argument("--language", choices=LANGUAGES, default="fr")
    parser.add_argument("--reposition", action="store_true", help="move ordinary windows into the visible work area")
    args = parser.parse_args()
    applications = [(name, path) for name, path in APPS if not args.apps or name in args.apps]
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="xj380-i18n-apps-") as directory:
        work = Path(directory)
        image = work / "system.img"
        run("cp", "--reflink=auto", "--sparse=always", args.image, image)
        stage(image, work, ROOT / "out/ctrlmenu.elf", "ctrlmenu", args.language, ROOT / "out/kernel.krl",
              ROOT / "out/graphics.sys", "original", "/users/audituser/desktop/I18n audit")
        # Every application must come from this build, including its newly
        # compiled catalog. A preexisting fixture can contain older binaries.
        for name, path in applications:
            parts = Path(path).parent.parts[1:]
            for depth in range(1, len(parts) + 1):
                subprocess.run(["mmd", "-i", str(image) + "@@1048576", "::/" + "/".join(parts[:depth])],
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            binary = observed_example(work, name) if name in EXAMPLES else ROOT / "out" / (name + ".elf")
            run("mcopy", "-o", "-i", str(image) + "@@1048576", binary, "::" + path)
        run("mcopy", "-o", "-i", str(image) + "@@1048576", build_probe(work, applications, LANGUAGES.index(args.language)),
            "::/apps/system/login/login.elf")
        acknowledgement_offset = prepare_acknowledgement(image, work)
        guest = AppsGuest(image, work, evidence)
        guest.image_spec = str(image) + "@@1048576"
        report = []
        normal_index = 0
        try:
            for index, (name, _) in enumerate(applications):
                if name == "snippingtool":
                    guest.wait(lambda text: "I18N_LAUNCH snippingtool" in text, timeout=300)
                    # Screen capture requests consent before creating its own
                    # window. Exercise that real prompt in the owned fixture.
                    for _ in range(30):
                        if any(row["name"] == name for row in records(guest.serial())):
                            break
                        guest.permission()
                        time.sleep(.3)
                text = guest.wait(lambda text: any(row["name"] == name for row in records(text)), timeout=300)
                row = next(row for row in records(text) if row["name"] == name)
                assert row["pid"] > 0 and row["windows"] > 0 and row["language"] == LANGUAGES.index(args.language), row
                time.sleep(2)
                for _ in range(3):
                    if not guest.permission():
                        break
                normal = name not in ("installer", "ctrlmenu", "launcher", "snippingtool")
                if args.reposition and normal:
                    # The production window manager cascades normal windows
                    # at 32px increments. Use ordinary title-bar dragging so
                    # large windows can be inspected without changing placement.
                    offset = 32 * (normal_index % 12 + 1)
                    guest.move(offset + 100, offset + 12)
                    guest.hmp("mouse_button 1")
                    time.sleep(.15)
                    dx, dy = 16 - offset, 28 - offset
                    while dx or dy:
                        x, y = max(-100, min(100, dx)), max(-100, min(100, dy))
                        guest.hmp(f"mouse_move {x} {y}")
                        dx -= x
                        dy -= y
                        time.sleep(.1)
                    guest.hmp("mouse_button 0")
                    time.sleep(.3)
                if normal:
                    normal_index += 1
                guest.screenshot(name)
                if name in EXAMPLES:
                    path = next(path for app, path in applications if app == name)
                    logfile = "::" + str(Path(path).parent / "i18n-lookup.log")
                    observed = subprocess.check_output(["mtype", "-i", str(image) + "@@1048576", logfile]).decode("utf-8")
                    status, language, key, value = observed.split("\n", 3)
                    assert status == "PASS" and int(language) == LANGUAGES.index(args.language), observed
                    catalog = json.loads((ROOT / "translations" / args.language / ("stardust_" + name + ".json")).read_text())
                    assert key == EXAMPLES[name] and value == catalog[key], observed
                    row["translation_observed"] = {"key": key, "text": value}
                report.append(row)
                with image.open("r+b", buffering=0) as disk:
                    disk.seek(acknowledgement_offset)
                    disk.write(struct.pack("<I", index + 1))
                    os.fsync(disk.fileno())
                print("CAPTURED:", args.language, name, flush=True)
            guest.wait(lambda text: "I18N_APPS DONE" in text, timeout=40)
            assert "Page fault virtual address (cr2)" not in guest.serial()
        except Exception:
            guest.screenshot("failure")
            raise
        finally:
            guest.close()
        (evidence / "verification.json").write_text(json.dumps({"status": "PASS", "locale": args.language,
            "applications": report}, indent=2))
        print("PASS:", len(report), "production apps opened with locale", args.language, flush=True)


if __name__ == "__main__":
    main()
