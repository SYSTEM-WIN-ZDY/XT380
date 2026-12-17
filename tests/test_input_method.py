"""Host tests execute the actual pinyin engine, codec and kernel settings service."""
import os
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


class InputMethodTests(unittest.TestCase):
    def test_utf8_commit_after_editor_click(self):
        source = (ROOT / 'user/texter/texter.cpp').read_text()
        def function(name):
            start = source.index('static void ' + name + '(')
            brace = source.index('{', start)
            depth, end = 1, brace + 1
            while depth:
                depth += (source[end] == '{') - (source[end] == '}')
                end += 1
            return source[start:end]
        program = r'''
#include <cassert>
#include <cstring>
#include <cstdio>
static char storage[256], *g_text = storage;
static int g_cursor, g_length, g_select_anchor = -1;
static bool allocate = true;
static bool ensure_capacity(int size) { return allocate && size <= 256; }
static void mark_dirty(bool) {}
static int txr_min(int a, int b) { return a < b ? a : b; }
static int txr_max(int a, int b) { return a > b ? a : b; }
''' + '\n'.join(function(name) for name in ['normalize_selection', 'delete_selection', 'insert_bytes']) + r'''
int main() {
    g_select_anchor = g_cursor = 0; // Mouse click with no drag.
    insert_bytes("事", 3); insert_bytes("实", 3);
    assert(!strcmp(g_text, "事实") && g_select_anchor == -1 && g_cursor == 6);
    g_select_anchor = g_cursor;
    insert_bytes("中", 3); insert_bytes("国", 3); insert_bytes("！", 3);
    assert(!strcmp(g_text, "事实中国！") && g_length == 15);
    g_select_anchor = 0;
    insert_bytes("你", 3); insert_bytes("好", 3);
    assert(!strcmp(g_text, "你好") && g_cursor == 6 && g_length == 6);
    allocate = false; g_select_anchor = 0;
    insert_bytes("错", 3);
    assert(!strcmp(g_text, "你好") && g_cursor == 6 && g_length == 6 && g_select_anchor == 0);
    puts("Editor click anchors, UTF-8 commits, replacement and allocation failure passed");
}
'''
        with tempfile.TemporaryDirectory() as directory:
            tmp = pathlib.Path(directory)
            (tmp / 'test.cpp').write_text(program)
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                            str(tmp / 'test.cpp'), '-o', str(tmp / 'test')], check=True)
            subprocess.run([str(tmp / 'test')], check=True,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})

    @classmethod
    def setUpClass(cls):
        sources = [ROOT / 'user/inmeth_pinyin/generate_lexicon.py'] + list((ROOT / 'user/inmeth_pinyin/data').glob('*'))
        index = ROOT / 'out/inmeth_pinyin/lexicon.generated.h'
        if not index.exists() or any(p.stat().st_mtime > index.stat().st_mtime for p in sources):
            subprocess.run(['python3', str(sources[0]), '--out', str(index)], check=True)

    def test_sentence_learning_and_prediction(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = pathlib.Path(directory)
            shutil.copy(ROOT / 'user/xapi/include/ime_utf8.h', tmp / 'ime_utf8.h')
            subprocess.run(['g++', '-std=c++17', '-O1', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                            '-fno-omit-frame-pointer', '-I', str(tmp), '-I', str(ROOT),
                            '-I', str(ROOT / 'out/inmeth_pinyin'),
                            str(ROOT / 'tests/ime_decoder_harness.cpp'),
                            str(ROOT / 'user/inmeth_pinyin/engine.cpp'),
                            str(ROOT / 'user/inmeth_pinyin/lexicon.cpp'),
                            str(ROOT / 'user/inmeth_pinyin/user_model.cpp'), '-o', str(tmp / 'test')], check=True)
            subprocess.run([str(tmp / 'test')], check=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})

    def test_kernel_sessions(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = pathlib.Path(directory)
            def stub(path, text):
                target = tmp / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(text)
            for name in ['input_method.h', 'input_method_platform.h', 'xime.h', 'ime_utf8.h']:
                shutil.copy(ROOT / 'OpenXJ380/include' / name, tmp / name)
            stub('task/pcb.h', r'''
#pragma once
#include <cstddef>
#include <cstdint>
struct vfs_node;
typedef vfs_node *vfs_node_t;
struct xtttp_dtt {};
struct process_control_block {
    uint64_t pid, ime_launch_generation;
    uint32_t ime_role;
    char *exe_path;
};
typedef process_control_block *pcb_t;
struct thread_control_block {
    pcb_t parent_group;
    uint64_t tid, ime_launch_generation;
    uint32_t ime_launch_role;
};
typedef thread_control_block *tcb_t;
tcb_t get_current_task();
''')
            stub('mutex.h', r'''
#pragma once
#include <task/pcb.h>
#include <cassert>
struct mutex_t { bool held; };
inline void mutex_create(mutex_t *m, bool) { m->held = false; }
inline void mutex_lock(mutex_t *m) { assert(!m->held); m->held = true; }
extern bool ime_test_abandoned, ime_test_aborted;
inline int mutex_lock_recoverable(mutex_t *m, bool *recovered) {
    *recovered = ime_test_abandoned; ime_test_abandoned = false; mutex_lock(m); return 0;
}
inline void mutex_unlock(mutex_t *m) { assert(m->held); m->held = false; }
inline bool mutex_abort_for_process(mutex_t *, pcb_t) {
    bool aborted = ime_test_aborted; ime_test_aborted = false; return aborted;
}
''')
            stub('proto.hpp', '''#pragma once
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <initializer_list>
uint64_t nanoTime();
inline void write_serial_fmt(const char *, ...) {}
''')
            stub('fs/vfs/vfs.h', '''#pragma once
#include <task/pcb.h>
char *normalize_path(const char *);
vfs_node_t vfs_open(const char *);
int vfs_close(vfs_node_t);
''')
            stub('user/user.h', '#include <task/pcb.h>\nstruct UserInfo { char name[64]; };\nextern UserInfo *current_user;\nbool user_session_is_ready();\nint create_user_process_from_file(char *, pcb_t, char **);\n')
            stub('user/permissions.h', '#pragma once\n#include <task/pcb.h>\nstruct page_directory_t;\n'
                 'enum ProcessCredentialSource { XPCS_SESSION, XPCS_VISITOR, XPCS_INHERIT };\n')
            shutil.copy(ROOT / 'OpenXJ380/include/user/process_launch.h', tmp / 'user/process_launch.h')
            stub('task/scheduler.h', '#include <task/pcb.h>\n')
            stub('syscall/xapi_user.h', r'''
#pragma once
#include <cstring>
inline void *xapi_current_pagedir() { return nullptr; }
inline bool copy_from_user_pagedir(void *, void *to, const void *from, size_t n) {
    if (!from) return false;
    memcpy(to, from, n); return true;
}
inline bool copy_to_user_pagedir(void *, void *to, const void *from, size_t n) {
    if (!to) return false;
    memcpy(to, from, n); return true;
}
''')
            import re
            definitions = (ROOT / 'OpenXJ380/include/syscall/pxapi.h').read_text()
            stub('syscall/pxapi.h', '\n'.join(re.findall(
                r'^#define\s+(?:XAPI_IME_\w+|MSG_\w+)\s+\d+.*$', definitions, re.M)))
            graphics = (ROOT / 'graphics/ime.cpp').read_text()
            stub('wayland_dispatch.inc',
                 graphics[graphics.index('static void synchronize_focus()'):graphics.index('void graphics_ime_text(')] +
                 graphics[graphics.index('uint64_t graphics_ime_set_context('):graphics.index('void graphics_ime_initialize(')] +
                 graphics[graphics.index('static void deliver_ready()'):graphics.index('void graphics_ime_poll()')])
            shutil.copy(ROOT / 'include/graphics/raw_input.h', tmp / 'raw_input.h')
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                            '-include', str(tmp / 'proto.hpp'), '-I', str(tmp),
                            '-I', str(ROOT / 'OpenXJ380/kernel'),
                            str(ROOT / 'tests/ime_session_harness.cpp'),
                            str(ROOT / 'OpenXJ380/kernel/input_method.cpp'), '-o', str(tmp / 'test')], check=True)
            subprocess.run([str(tmp / 'test')], check=True,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})

    def test_utf8_and_pinyin_engine(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = pathlib.Path(directory)
            shutil.copy(ROOT / 'user/xapi/include/ime_utf8.h', tmp / 'ime_utf8.h')
            source = r'''
#include <cassert>
#include <cstring>
#include <cstdio>
#include "ime_utf8.h"
#include "user/inmeth_pinyin/engine.h"
int main() {
    assert(ime_utf8_valid("中文😀", 32));
    assert(!ime_utf8_valid("\xc0\xaf", 3));
    assert(!ime_utf8_valid("\xed\xa0\x80", 4));
    assert(!ime_utf8_valid("\xf4\x90\x80\x80", 5));
    assert(!ime_utf8_valid("\xe4\xb8", 3));
    assert(ime_utf8_pack("中", 3) == 0xadb8e4);
    assert(ime_utf8_previous("a中😀", 8) == 4);
    PinyinEngine engine;
    XImeReply reply; XImeUi ui; bool changed;
    unsigned long long sequence = 1;
    auto event = [&](uint64_t type, uint64_t value, uint32_t mods = 0, uint32_t kind = XIME_EVENT_KEY) {
        XImeEvent e = {}; e.size = sizeof(e); e.version = 1;
        e.session = 10; e.sequence = sequence++; e.context = 100;
        e.message = type; e.value = value; e.modifiers = mods; e.kind = kind; e.mode = 1;
        engine.process(e, &reply, &ui, &changed);
        assert(reply.session == e.session && reply.sequence == e.sequence && reply.context == e.context);
        assert(ime_utf8_valid(reply.text, sizeof(reply.text)));
    };
    auto type = [&](const char *s) {
        for (; *s; ++s) { event(10, *s); event(0, *s); event(9, *s); }
    };
    type("nihao");
    assert(!strcmp(engine.composition, "nihao"));
    assert(ui.visible && ui.count && !strcmp(ui.candidates[0], "你好"));
    event(10, ' '); assert(reply.action == XIME_REPLY_CONSUMED);
    event(0, ' '); assert(reply.action == XIME_REPLY_COMMIT_UTF8 && !strcmp(reply.text, "你好"));
    event(9, ' '); assert(reply.action == XIME_REPLY_CONSUMED);
    assert(!ui.visible);
    type("zhongguo"); event(0, '1'); assert(!strcmp(reply.text, "中国"));
    type("ni"); event(0, 'A', XIME_MOD_SHIFT); assert(!strcmp(reply.text, "niA"));
    type("ni"); event(0, 'n', XIME_MOD_CAPS); assert(!strcmp(reply.text, "nin"));
    type("ni"); event(9, XIME_KEY_SHIFT, XIME_MOD_SHIFT_TAP);
    assert(changed && engine.mode == 0 && !strcmp(reply.text, "ni"));
    event(0, 'a'); assert(reply.action == XIME_REPLY_PASS);
    event(9, XIME_KEY_SHIFT); assert(!changed && engine.mode == 0);
    event(9, XIME_KEY_SHIFT, XIME_MOD_SHIFT_TAP); assert(changed && engine.mode == 1);
    type("ni"); event(7, '\b'); assert(!strcmp(engine.composition, "n"));
    event(7, 128); assert(!ui.visible);
    type("zhongguo"); event(0, 0, 0, XIME_EVENT_CANDIDATE); assert(!strcmp(reply.text, "中国"));
    type("zhong"); char first[64]; strcpy(first, ui.candidates[0]);
    event(0, '='); assert(ui.page == 1 && strcmp(first, ui.candidates[0]));
    event(0, '-'); assert(ui.page == 0 && !strcmp(first, ui.candidates[0]));
    event(7, '\n'); assert(!strcmp(reply.text, "zhong") && !ui.visible);
    type("nihaoma"); event(0, ' '); assert(!strcmp(reply.text, "你好吗"));
    type("nv"); assert(ui.count > 0);
    for (int i=0; i<1000; ++i) event(0, 'a');
    assert(strlen(engine.composition) < XIME_TEXT_BYTES);
    event(0, 0, 0, XIME_EVENT_RESET); assert(!engine.composition[0]);
    puts("UTF-8 and pinyin behavioral tests passed");
}
'''
            (tmp / 'test.cpp').write_text(source)
            subprocess.run(['g++', '-std=c++17', '-O1', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                            '-fno-omit-frame-pointer', '-I', str(tmp), '-I', str(ROOT),
                            str(tmp / 'test.cpp'), str(ROOT / 'user/inmeth_pinyin/engine.cpp'),
                            str(ROOT / 'user/inmeth_pinyin/lexicon.cpp'),
                            str(ROOT / 'user/inmeth_pinyin/user_model.cpp'),
                            '-I', str(ROOT / 'out/inmeth_pinyin'), '-o', str(tmp / 'test')], check=True)
            subprocess.run([str(tmp / 'test')], check=True, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})

    def test_kernel_settings_service(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = pathlib.Path(directory)
            def stub(path, text):
                target = tmp / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(text)
            stub('input_method.h', r"""
#pragma once
#include <cstddef>
#include <cstdint>
#include <xime.h>
struct vfs_node;
typedef vfs_node *vfs_node_t;
#define TASK_APPLICATION_LEVEL 2
typedef void *pcb_t;
struct thread_control_block { int task_level; unsigned ime_config_depth, ime_storage_depth;
                              const char *permission_profile_owner = nullptr; };
typedef thread_control_block *tcb_t;
tcb_t get_current_task();
enum ImeFileOperation { IME_FILE_READ, IME_FILE_WRITE, IME_FILE_REMOVE, IME_FILE_MOUNT,
                        IME_FILE_LOOKUP, IME_FILE_LIST, IME_FILE_STAT, IME_FILE_READ_WRITE };
bool ime_vfs_access(vfs_node_t, const char *, ImeFileOperation);
void ime_vfs_resolved_name(vfs_node_t, const char *);
""")
            stub('user/permissions.h', '#pragma once\n#include <input_method.h>\n'
                 'inline bool permissions_file_access(vfs_node_t, const char *, int) { return true; }\n'
                 'inline bool permissions_file_requirements(vfs_node_t, const char *, int, uint8_t *) { return true; }\n'
                 'inline bool permissions_dialog_metadata(vfs_node_t, int) { return false; }\n')
            stub('fs/vfs/vfs.h', r"""
#pragma once
#include <input_method.h>
#define file_dir 2
#define file_block 4
#define file_symlink 16
struct vfs_node { vfs_node_t parent, linkto; char *name; uint64_t ime_protection; size_t size; unsigned type; };
extern vfs_node_t rootdir;
char *normalize_path(const char *);
vfs_node_t vfs_open(const char *);
int vfs_close(vfs_node_t);
int vfs_mkfile(const char *);
int vfs_delete(vfs_node_t);
int vfs_resize(vfs_node_t, size_t);
size_t vfs_read(vfs_node_t, void *, size_t, size_t);
size_t vfs_write(vfs_node_t, void *, size_t, size_t);
""")
            stub('graphics/ime_platform.h', '#pragma once\nint xj380_ime_install_platform();\n')
            stub('krlibc.h', '#include <cctype>\n#include <cstdlib>\n#include <cstring>\n#include <cstdio>\n')
            stub('mm/alloc/alloc.h', '#include <cstdlib>\n')
            for name in ['xime.h', 'input_method_platform.h', 'ime_utf8.h', 'xapi_json.h']:
                shutil.copy(ROOT / 'OpenXJ380/include' / name, tmp / name)
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                            '-I', str(tmp), '-I', str(ROOT / 'OpenXJ380/kernel'),
                            str(ROOT / 'tests/ime_config_harness.cpp'),
                            str(ROOT / 'OpenXJ380/kernel/ime_config.cpp'), str(ROOT / 'graphics/ime/platform.cpp'),
                            str(ROOT / 'OpenXJ380/lib/xapi_json.cpp'),
                            '-o', str(tmp / 'test')], check=True)
            subprocess.run([str(tmp / 'test')], check=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
            subprocess.run([str(tmp / 'test'), '--generic'], check=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})

    def test_abi_numbers_and_copies(self):
        import re
        expected = ['REGISTER', 'ENUM', 'GET_STATE', 'SET_ACTIVE', 'UNREGISTER', 'ATTACH',
                    'GET_EVENT', 'REPLY_EVENT', 'UPDATE_UI', 'SET_MODE', 'SET_CONTEXT', 'USER_DATA']
        for path in ['include/syscall/pxapi.h', 'OpenXJ380/include/syscall/pxapi.h',
                     'user/xapi/include/libsys.h', 'OpenXJ380/user/xapi/include/libsys.h']:
            text = (ROOT / path).read_text()
            values = re.findall(r'^#define\s+(XAPI_\w+)\s+(\d+)\s*$', text, re.M)
            for offset, name in enumerate(expected):
                number = str(7474 + offset)
                self.assertEqual([key for key, val in values if val == number], ['XAPI_IME_' + name], path)
        for path in ['include/xime.h', 'OpenXJ380/include/xime.h']:
            self.assertEqual((ROOT / path).read_text(), (ROOT / 'user/xapi/include/xime.h').read_text())


if __name__ == '__main__':
    unittest.main()
