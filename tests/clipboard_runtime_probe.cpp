// Manual QEMU probe. Link with the ordinary GUI XAPI objects, then launch after login.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <x3api.h>

static volatile UINT64 delivered;
static volatile bool   started;
static HDLE            window;
static int             failures;
static char directory[128], destination[160], copy_source[160], move_source[160];
static volatile bool watch_copy, watch_move;

static void check(const char *name, bool passed)
{
    char report[160];
    snprintf(report, sizeof(report), "[clipboard-runtime] %s: %s\n", name, passed ? "PASS" : "FAIL");
    xapi_OutputSerial(report);
    if (!passed) __atomic_fetch_add(&failures, 1, __ATOMIC_RELAXED);
}

static void publish_image()
{
    struct Image
    {
        XClipImage header;
        UINT32 pixels[32 * 32];
    } image = {{sizeof(XClipImage), XCLIP_ABI_VERSION, 32, 32, 128, 0}, {}};
    for (unsigned y = 0; y < 32; ++y)
        for (unsigned x = 0; x < 32; ++x)
            image.pixels[y * 32 + x] = ((x / 4 + y / 4) & 1) ? 0xff20dd20U : 0xffcc20ddU;
    XClipOffer offer = {};
    offer.size = sizeof(offer); offer.version = XCLIP_ABI_VERSION; offer.count = 1;
    offer.entries[0] = {XCLIP_RGBA8, 0, (XClipU64)&image, sizeof(image)};
    check("interactive-image-copy", xapi_ClipboardSetData(&offer) > 0);
}

static void publish_file(bool move)
{
    const char *source = move ? move_source : copy_source;
    int fd = open(source, O_CREAT | O_EXCL | O_WRONLY, 0644);
    const char content[] = "XJ380 clipboard file\n";
    bool created = fd >= 0 && write(fd, content, sizeof(content) - 1) == sizeof(content) - 1;
    if (fd >= 0) close(fd);
    if (!created) { check("interactive-file-create", false); return; }
    struct Packet { XClipFiles files; XClipPath path; char text[160]; } packet = {};
    packet.files = {sizeof(XClipFiles), XCLIP_ABI_VERSION, 1, move ? XCLIP_FILE_MOVE : XCLIP_FILE_COPY};
    packet.path = {sizeof(XClipFiles) + sizeof(XClipPath), (XClipU32)strlen(source) + 1};
    memcpy(packet.text, source, packet.path.bytes);
    XClipOffer offer = {};
    offer.size = sizeof(offer); offer.version = XCLIP_ABI_VERSION; offer.count = 1;
    offer.entries[0] = {XCLIP_FILES, 0, (XClipU64)&packet, sizeof(packet)};
    bool published = xapi_ClipboardSetData(&offer) > 0;
    check("interactive-file-publish", published);
    if (!published) return;
    __atomic_store_n(move ? &watch_move : &watch_copy, true, __ATOMIC_RELEASE);
    char *arguments[] = {destination, NULL}; // Existing file manager: argv[0] is its directory.
    check("interactive-file-manager-launch", (INT64)xapi_RunArgs((char *)"/apps/system/fmanager/fmanager.elf", arguments) > 0);
}

static void receive(UINT64 type, UINT64 high, UINT64)
{
    if (type == MSG_PASTE) __atomic_store_n(&delivered, high, __ATOMIC_RELEASE);
    if (type == MSG_LBUTTON) __atomic_store_n(&started, true, __ATOMIC_RELEASE);
    if (type == MSG_CRL && high == 501) publish_image();
    if (type == MSG_CRL && high == 502) publish_file(false);
    if (type == MSG_CRL && high == 503) publish_file(true);
}

static bool file_matches(const char *path)
{
    char text[64] = {};
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    int bytes = (int)read(fd, text, sizeof(text) - 1);
    close(fd);
    return bytes == (int)(sizeof("XJ380 clipboard file\n") - 1) && !strcmp(text, "XJ380 clipboard file\n");
}

static void verify_file_job(bool move)
{
    volatile bool *watch = move ? &watch_move : &watch_copy;
    if (!__atomic_load_n(watch, __ATOMIC_ACQUIRE)) return;
    char target[192];
    snprintf(target, sizeof(target), "%s/%s", destination, move ? "move.txt" : "copy.txt");
    if (!file_matches(target)) return;
    struct stat st;
    bool source_exists = stat(move ? move_source : copy_source, &st) == 0;
    XClipInfo info;
    if (move && (source_exists || xapi_ClipboardQuery(&info) != -ENODATA)) return;
    __atomic_store_n(watch, false, __ATOMIC_RELEASE);
    check(move ? "interactive-file-move" : "interactive-file-copy", move ? !source_exists : source_exists);
}

extern "C" int main(int, char **, char **)
{
    XWINDOW description = {620, 250, (char *)"Clipboard runtime probe", XWIN_NORMAL};
    xapi_CreateWindow(&window, &description);
    SetMsgPrcor(window, receive);
    xapi_DrawText(window, 24, 25, (char *)"Click this window to start the clipboard probe", 12, 0x0066aaff);
    xapi_RefreshWindow(window);
    while (!__atomic_load_n(&started, __ATOMIC_ACQUIRE))
        xapi_Sleep(20);
    check("attach", xapi_ClipboardAttach(window, XCLIP_STANDARD, XCLIP_ALL_FORMATS) == 0);
    int child = fork();
    if (!child) exit(xapi_ClipboardSetText("跨进程 😀", sizeof("跨进程 😀") - 1) < 0 ? 1 : 0);
    int status = -1;
    check("publisher-exit", child > 0 && waitpid(child, &status, 0) == child && status == 0);
    XClipResult paste = xapi_RequestPaste(window, 0);
    char        diagnostic[96];
    snprintf(diagnostic, sizeof(diagnostic), "[clipboard-runtime] request=%lld\n", paste);
    xapi_OutputSerial(diagnostic);
    for (int retry = 0; retry < 200 && !__atomic_load_n(&delivered, __ATOMIC_ACQUIRE); ++retry)
        xapi_Sleep(5);
    check("message-delivery", paste > 0 && delivered == (UINT64)paste);
    check("replace-live-clipboard", xapi_ClipboardSetText("new", 3) > 0);
    char        text[256] = {};
    XClipResult bytes     = xapi_ReadPaste((UINT64)paste, XCLIP_TEXT, text, sizeof(text) - 1);
    check("snapshot-after-copy-and-exit",
          bytes == (XClipResult)(sizeof("跨进程 😀") - 1) && !strcmp(text, "跨进程 😀"));
    child = fork();
    if (!child)
    {
        XClipInfo info;
        exit(xapi_GetPasteInfo((UINT64)paste, &info) == -ESTALE ? 0 : 1);
    }
    status = -1;
    check("ticket-owner", child > 0 && waitpid(child, &status, 0) == child && status == 0);
    check("finish", xapi_FinishPaste((UINT64)paste, 0) == 0);
    XClipInfo info;
    check("finished-ticket", xapi_GetPasteInfo((UINT64)paste, &info) == -ESTALE);
    check("invalid-utf8", xapi_ClipboardSetText("\xc0\xaf", 2) == -EINVAL);

    struct ImagePacket
    {
        XClipImage header;
        UINT32     pixel;
    } image = {
        {sizeof(XClipImage), XCLIP_ABI_VERSION, 1, 1, 4, 0},
        0x7f563412
    };
    XClipOffer offer = {};
    offer.size       = sizeof(offer);
    offer.version    = XCLIP_ABI_VERSION;
    offer.count      = 1;
    offer.entries[0] = {XCLIP_RGBA8, 0, (XClipU64)&image, sizeof(image)};
    check("publish-image", xapi_ClipboardSetData(&offer) > 0);
    paste                = xapi_RequestPaste(window, 0);
    ImagePacket imported = {};
    check("image-transfer", paste > 0 &&
                                xapi_ReadPaste(paste, XCLIP_RGBA8, &imported, sizeof(imported)) == sizeof(imported) &&
                                !memcmp(&image, &imported, sizeof(image)));
    xapi_FinishPaste(paste, 0);

    struct FilePacket
    {
        XClipFiles header;
        XClipPath  path;
        char       name[64];
    } file = {
        {sizeof(XClipFiles), XCLIP_ABI_VERSION, 1, XCLIP_FILE_MOVE},
        {sizeof(XClipFiles) + sizeof(XClipPath), sizeof("/users/cliptest/source.txt")},
        "/users/cliptest/source.txt"
    };
    offer.entries[0] = {XCLIP_FILES, 0, (XClipU64)&file, sizeof(file)};
    check("publish-files", xapi_ClipboardSetData(&offer) > 0);
    paste                 = xapi_RequestPaste(window, 0);
    XClipResult contender = xapi_RequestPaste(window, 0);
    check("move-exclusive", paste > 0 && contender > 0 && xapi_ClipboardClaimMove(paste) == 0 &&
                                xapi_ClipboardClaimMove(contender) == -EBUSY);
    XClipResult revision = xapi_ClipboardSetText("preserved", 9);
    check("move-finish-preserves-later-copy", xapi_FinishPaste(paste, XCLIP_FINISH_MOVED) == 0 &&
                                                  xapi_ClipboardQuery(&info) == 0 && info.revision == (UINT64)revision);
    check("move-cannot-replay", xapi_ClipboardClaimMove(contender) == -EBUSY);
    xapi_FinishPaste(contender, 0);

    UINT64         input     = xapi_PutTextInputBox(window, 24, 70, 500, (char *)"abc中def");
    XTextSelection selection = {sizeof(selection), XCLIP_ABI_VERSION, 3, 6};
    check("selection", xapi_TextInputSetSelection(window, input, &selection) == 0);
    check("publish-native-text", xapi_ClipboardSetText("文", 3) > 0);
    check("native-paste", xapi_RequestPaste(window, input) == 0);
    memset(text, 0, sizeof(text));
    xapi_GetTextInputBox(input, text);
    check("native-replace-selection", !strcmp(text, "abc文def"));
    selection.anchor = 3;
    selection.cursor = 6;
    xapi_TextInputSetSelection(window, input, &selection);
    char oversized[256];
    memset(oversized, 'x', sizeof(oversized));
    xapi_ClipboardSetText(oversized, sizeof(oversized));
    check("capacity-error", xapi_RequestPaste(window, input) == -ENOSPC);
    xapi_GetTextInputBox(input, text);
    xapi_TextInputGetSelection(window, input, &selection);
    check("capacity-preserves-text-and-selection",
          !strcmp(text, "abc文def") && selection.anchor == 3 && selection.cursor == 6);
    check("readonly",
          xapi_TextInputSetFlags(window, input, XTEXT_READ_ONLY) == 0 && xapi_RequestPaste(window, input) == -EROFS);
    xapi_TextInputSetFlags(window, input, 0);
    selection.anchor = 4;
    selection.cursor = 6;
    check("reject-mid-scalar", xapi_TextInputSetSelection(window, input, &selection) == -EINVAL);
    xapi_ClipboardSetText("Clipboard ready 中文 😀", sizeof("Clipboard ready 中文 😀") - 1);
    UINT64 second = xapi_PutTextInputBox(window, 24, 120, 500, (char *)"Select and copy text here");
    (void)second;
    xapi_DrawRect(window, 24, 25, 590, 48, 0xffffffff, true);
    xapi_DrawText(window, 24, 25,
                  (char *)(failures ? "FAIL: inspect serial log" : "PASS: select text, Ctrl+C / Ctrl+V"), 12,
                  failures ? 0xcc0000ff : 0x008800ff);
    for (unsigned i = 0; i < 1024; ++i)
    {
        snprintf(directory, sizeof(directory), "/tmp/xclip-probe-%d-%u", getpid(), i);
        if (mkdir(directory, 0700) == 0) break;
    }
    snprintf(destination, sizeof(destination), "%s/paste", directory);
    mkdir(destination, 0700);
    snprintf(copy_source, sizeof(copy_source), "%s/copy.txt", directory);
    snprintf(move_source, sizeof(move_source), "%s/move.txt", directory);
    xapi_Button(window, 501, 24, 175, (char *)"Copy image");
    xapi_Button(window, 502, 210, 175, (char *)"Copy file");
    xapi_Button(window, 503, 350, 175, (char *)"Cut file");
    xapi_RefreshWindow(window);
    check("complete", __atomic_load_n(&failures, __ATOMIC_RELAXED) == 0);
    for (;;)
    {
        verify_file_job(false);
        verify_file_job(true);
        xapi_Sleep(100);
    }
}
