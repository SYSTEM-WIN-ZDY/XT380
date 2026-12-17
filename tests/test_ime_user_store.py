"""Execute the production private learning store and VFS policy under sanitizers."""
import os
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


class ImeUserStoreTests(unittest.TestCase):
    def test_transactions_privacy_async_and_generation(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = pathlib.Path(directory)

            def stub(path, text):
                target = tmp / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(text)

            stub('user/permissions.h', '#pragma once\n#include <input_method.h>\n'
                 'inline bool permissions_file_access(vfs_node_t, const char *, int) { return true; }\n'
                 'inline bool permissions_file_requirements(vfs_node_t, const char *, int, uint8_t *) { return true; }\n'
                 'inline bool permissions_dialog_metadata(vfs_node_t, int) { return false; }\n')
            stub('input_method.h', r'''
#pragma once
#include <cstddef>
#include <cstdint>
#include <xime.h>
struct vfs_node;
typedef vfs_node *vfs_node_t;
typedef void *pcb_t;
#define TASK_APPLICATION_LEVEL 2
struct thread_control_block { int task_level; unsigned ime_config_depth, ime_storage_depth;
                              const char *permission_profile_owner = nullptr; };
typedef thread_control_block *tcb_t;
tcb_t get_current_task();
enum ImeFileOperation { IME_FILE_READ, IME_FILE_WRITE, IME_FILE_REMOVE, IME_FILE_MOUNT, IME_FILE_LOOKUP, IME_FILE_LIST, IME_FILE_STAT, IME_FILE_READ_WRITE };
bool ime_vfs_access(vfs_node_t, const char *, ImeFileOperation);
void ime_vfs_resolved_name(vfs_node_t, const char *);
void ime_reset_input();
size_t create_kernel_thread(void *, void *, char *, pcb_t);
''')
            stub('fs/vfs/vfs.h', r'''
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
int vfs_mkdir(const char *);
int vfs_delete(vfs_node_t);
int vfs_resize(vfs_node_t, size_t);
size_t vfs_read(vfs_node_t, void *, size_t, size_t);
size_t vfs_write(vfs_node_t, void *, size_t, size_t);
''')
            stub('mutex.h', r'''
#pragma once
#include <input_method.h>
#include <cassert>
typedef unsigned spin_t;
#define SPIN_INIT 0
inline void spin_lock(spin_t *s) { assert(!*s); *s = 1; }
inline void spin_unlock(spin_t *s) { assert(*s); *s = 0; }
struct mutex_t { bool held; };
inline void mutex_create(mutex_t *m, bool) { m->held = false; }
extern bool store_call_active, expected_store_irq, test_irq_enabled;
inline int mutex_lock_recoverable(mutex_t *m) {
    if (store_call_active) assert(test_irq_enabled == expected_store_irq);
    assert(!m->held); m->held = true; return 0;
}
inline void mutex_unlock(mutex_t *m) { assert(m->held); m->held = false; }
inline bool mutex_abort_for_process(mutex_t *, pcb_t) { return false; }
''')
            stub('task/scheduler.h', '#pragma once\nextern bool test_scheduler_ready;\n'
                 'extern unsigned test_scheduler_depth;\n'
                 'inline bool scheduler_is_enabled() { return test_scheduler_ready && !test_scheduler_depth; }\n'
                 'inline void scheduler_sleep_ns(uint64_t) {}\n')
            stub('proto.hpp', '#pragma once\nextern bool test_irq_enabled;\n'
                 'inline void enable_intr() { test_irq_enabled = true; }\n'
                 'inline void disable_intr() { test_irq_enabled = false; }\n')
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
            stub('graphics/ime_platform.h', '#pragma once\nint xj380_ime_install_platform();\n')
            stub('krlibc.h', '#pragma once\n#include <cctype>\n#include <cstdlib>\n#include <cstring>\n#include <cstdio>\n'
                 'extern bool test_irq_enabled;\n'
                 'inline bool are_interrupts_enabled() { return test_irq_enabled; }\n')
            stub('mm/alloc/alloc.h', '#include <cstdlib>\n')
            for name in ['xime.h', 'input_method_platform.h', 'ime_utf8.h', 'xapi_json.h']:
                shutil.copy(ROOT / 'OpenXJ380/include' / name, tmp / name)
            source = r'''
#define main old_config_main
#include "tests/ime_config_harness.cpp"
#undef main
#include "OpenXJ380/kernel/ime_user_store.cpp"
bool test_irq_enabled, no_interrupt, store_call_active, expected_store_irq;
bool test_scheduler_ready = true;
unsigned test_scheduler_depth;
static unsigned role = 1, resets;
static const char *account = "alice";
static const char *engine_id = "vendor.pinyin";
static size_t worker_tid = 1;
size_t create_kernel_thread(void *, void *, char *, pcb_t) { return worker_tid; }
void ime_reset_input() { ++resets; }
int vfs_mkdir(const char *path) {
    if (store_call_active) assert(test_irq_enabled == expected_store_irq);
    int result = vfs_mkfile(path);
    if (!result) nodes[path]->type = file_dir;
    return result;
}
int ime_user_authorize(const XImeUserData *r, ImeUserIdentity *out) {
    if (store_call_active) assert(test_irq_enabled == expected_store_irq);
    if (!role || (role == 1 && (r->session != 10 || r->operation == XIME_DATA_CLEAR || r->operation == XIME_DATA_SET_ENABLED || r->operation == XIME_DATA_SET_OPTIONS))) return -EPERM;
    if (role == 3 && r->operation != XIME_DATA_INFO && r->operation != XIME_DATA_CLEAR &&
        r->operation != XIME_DATA_SET_ENABLED && r->operation != XIME_DATA_SET_OPTIONS) return -EPERM;
    if (r->id[0] && strcmp(r->id, engine_id)) return -EPERM;
    strcpy(out->user, account); strcpy(out->id, engine_id); return 0;
}
int main(int argc, char **) {
    if (argc > 1) {
        assert(generic_platform_test() == 0);
        engine_id = "acme.compose";
        ime_user_store_initialize();
        char bytes[16] = "opaque-model";
        XImeUserData r = {}; r.size = sizeof(r); r.version = 2; r.session = 10;
        r.operation = XIME_DATA_LOAD; r.capacity = sizeof(bytes); r.buffer = (uint64_t)bytes;
        auto invoke = [&]() { return ime_user_store_syscall((uint64_t)&r); };
        assert(invoke() == 0 && r.flags == 129 && r.generation == 1);
        strcpy(bytes, "opaque-model"); r.operation = XIME_DATA_SAVE; r.length = 13; r.flags = 0;
        assert(invoke() == 0);
        role = 3; r.operation = XIME_DATA_SET_OPTIONS; r.flags = 1;
        assert(invoke() == 0 && r.flags == 1 && r.generation == 2 && r.length == 13);
        r.flags = 65; assert(invoke() == -EINVAL);
        r.flags = 129; assert(invoke() == 0 && r.flags == 129 && r.length == 13);
        r.operation = XIME_DATA_CLEAR; r.flags = 0;
        assert(invoke() == 0 && r.flags == 129 && !r.length);
        assert(!vfs_open("/data/private/people/u616c696365.0"));
        assert(nodes.count("/data/private/people/u616c696365.0"));
        puts("Opaque provider option bit 128 and custom private storage passed");
        return 0;
    }
    assert(xj380_ime_install_platform() == 0);
    ime_user_store_initialize();
    char data[64] = {};
    auto request = [&](unsigned operation) {
        XImeUserData r = {}; r.size = sizeof(r); r.version = 2; r.session = 10;
        r.operation = operation; r.buffer = (uint64_t)data; r.capacity = sizeof(data); return r;
    };
    auto call = [&](XImeUserData &r) {
        bool entry = test_irq_enabled;
        expected_store_irq = !no_interrupt && scheduler_is_enabled() ? true : entry;
        store_call_active = true;
        int64_t result = ime_user_store_syscall((uint64_t)&r);
        store_call_active = false;
        assert(test_irq_enabled == (entry && !no_interrupt));
        return result;
    };
    // The real service enters with IF clear from either syscall dispatcher.
    // Authorization and the transaction's blocking mutex/VFS work must run
    // with IRQs available, preserving entry IF and the boot/nested-depth gates.
    auto denied = request(XIME_DATA_LOAD);
    role = 0;
    for (unsigned gates = 0; gates < 16; ++gates) {
        test_irq_enabled = (gates & 1) != 0;
        no_interrupt = (gates & 2) != 0;
        test_scheduler_ready = (gates & 4) == 0;
        test_scheduler_depth = gates & 8 ? 2 : 0;
        assert(call(denied) == -EPERM);
    }
    test_irq_enabled = no_interrupt = false;
    test_scheduler_ready = true;
    test_scheduler_depth = 0;
    assert(ime_user_store_syscall(0) == -EFAULT && !test_irq_enabled);
    role = 1;
    auto load = request(XIME_DATA_LOAD);
    role = 0; assert(call(load) == -EPERM && nodes.empty()); role = 1;
    assert(call(load) == 0 && load.generation == 1 && !load.length && (load.flags & XIME_DATA_ENABLED));
    auto save = request(XIME_DATA_SAVE); save.generation = load.generation;
    strcpy(data, "alpha"); save.length = 6; assert(call(save) == 0);
    strcpy(data, "bravo"); save.length = 6; assert(call(save) == 0);
    memset(data, 0, sizeof(data)); assert(call(load) == 0 && !strcmp(data, "bravo"));
    const char *first = "/users/alice/ime/e76656e646f722e70696e79696e/u616c696365.0";
    const char *second = "/users/alice/ime/e76656e646f722e70696e79696e/u616c696365.1";
    assert(!vfs_open(first) && !vfs_open(second));
    assert(!ime_vfs_access(nullptr, "/USERS/ALICE/IME/new", IME_FILE_WRITE));
    assert(!ime_vfs_access(nullptr, "/users/alice", IME_FILE_REMOVE));
    assert(!ime_vfs_access(nodes["/users/alice"], nullptr, IME_FILE_REMOVE));
    vfs_node alias = {}; alias.name = (char *)"VENDOR~1.PIN"; alias.parent = nodes["/users/alice/ime"];
    ime_vfs_resolved_name(&alias, "vendor.pinyin");
    assert(!ime_vfs_access(&alias, nullptr, IME_FILE_READ));
    contents[nodes[second]].back() ^= 1; // Corrupt newest: recover the other verified snapshot.
    memset(data, 0, sizeof(data)); assert(call(load) == 0 && !strcmp(data, "alpha"));
    strcpy(data, "pending"); save.length = 8; save.flags = XIME_DATA_ASYNC;
    worker_started = 1;
    assert(call(save) == -EAGAIN && !save_job);
    worker_started = 0; worker_tid = 0;
    assert(call(save) == -ENOMEM && !save_job && !worker_started);
    worker_tid = 1;
    assert(call(save) == 0 && worker_started == 2);
    auto status = request(XIME_DATA_STATUS); assert(call(status) == 0 && (status.flags & XIME_DATA_PENDING));
    auto clear = request(XIME_DATA_CLEAR); role = 3;
    assert(call(clear) == 0 && clear.generation == 2 && resets == 1); role = 1;
    assert(service_save_job()); // The old generation must not resurrect cleared data.
    status.flags = 0; assert(call(status) == -ESTALE);
    load = request(XIME_DATA_LOAD); assert(call(load) == 0 && !load.length && load.generation == 2);
    save.flags = 0; assert(call(save) == -ESTALE);
    auto toggle = request(XIME_DATA_SET_ENABLED); toggle.flags = 0; role = 3;
    assert(call(toggle) == 0 && !(toggle.flags & XIME_DATA_ENABLED)); role = 1;
    save.generation = toggle.generation; assert(call(save) == -EPERM);
    role = 3; toggle.flags = XIME_DATA_ENABLED; assert(call(toggle) == 0); role = 1;
    save.generation = toggle.generation; strcpy(data, "learned"); save.length = 8;
    save.flags = XIME_DATA_ASYNC; assert(call(save) == 0 && service_save_job());
    assert(call(status) == 0 && !(status.flags & XIME_DATA_PENDING));
    load = request(XIME_DATA_LOAD); assert(call(load) == 0 && !strcmp(data, "learned"));
    account = "bob"; load = request(XIME_DATA_LOAD); assert(call(load) == 0 && !load.length);
    account = "alice"; load = request(XIME_DATA_LOAD); assert(call(load) == 0 && !strcmp(data, "learned"));
    load.capacity = 2; assert(call(load) == -ENOSPC && load.length == 8);
    role = 3; load = request(XIME_DATA_LOAD); assert(call(load) == -EPERM); role = 1;
    auto bad = request(XIME_DATA_SAVE); bad.length = XIME_USER_DATA_LIMIT + 1; assert(call(bad) == -EINVAL);
    bad = request(XIME_DATA_LOAD); bad.buffer = 0; assert(call(bad) == -EINVAL);

    // Upgrade the bundled engine's V1 slots into the explicit /config location.
    // Third-party input methods above retain their existing storage layout.
    engine_id = "xingji.pinyin";
    const char *old = "/users/alice/ime/e78696e676a692e70696e79696e/u616c696365.0";
    const char *migrated = "/config/xingji-pinyin/users/u616c696365.0";
    {
        StoreScope scope;
        assert(directory("/users/alice/ime/e78696e676a692e70696e79696e"));
        StoreHeader header = {STORE_MAGIC, 1, 8, 1, 9, 20, 0, 0};
        assert(write_slot(old, &header, "history"));
    }
    load = request(XIME_DATA_LOAD);
    fail_store_write = true;
    assert(call(load) == -EIO && nodes.count(old));
    fail_store_write = false;
    assert(call(load) == 0 && load.generation == 9 && !strcmp(data, "history"));
    assert((load.flags & XIME_DATA_PUNCTUATION) && !(load.flags & XIME_DATA_PREDICTION));
    assert(!nodes.count(old) && nodes.count(migrated));
    assert(!vfs_open(migrated));
    assert(!ime_vfs_access(nullptr, "/CONFIG/XINGJI-PINYIN/users/new", IME_FILE_WRITE));
    assert(!ime_vfs_access(nullptr, "/config", IME_FILE_REMOVE));
    assert(ime_vfs_access(nullptr, "/config/README.md", IME_FILE_READ));
    vfs_node alias_config = {}; alias_config.name = (char *)"XINGJI~1"; alias_config.parent = nodes["/config"];
    ime_vfs_resolved_name(&alias_config, "xingji-pinyin");
    vfs_node child = {}; child.name = (char *)"data"; child.parent = &alias_config;
    assert(!ime_vfs_access(&child, nullptr, IME_FILE_READ));
    save = request(XIME_DATA_SAVE); save.generation = load.generation;
    save.length = 8; save.flags = XIME_DATA_ASYNC;
    assert(call(save) == 0);
    auto preferences = request(XIME_DATA_SET_OPTIONS);
    preferences.generation = load.generation;
    preferences.flags = XIME_DATA_OPTIONS;
    role = 3; assert(call(preferences) == 0 && preferences.generation == 10);
    auto stale = request(XIME_DATA_SET_OPTIONS); stale.generation = 9;
    assert(call(stale) == -ESTALE);
    role = 1; assert(service_save_job());
    status = request(XIME_DATA_STATUS); assert(call(status) == -ESTALE);
    load = request(XIME_DATA_LOAD); assert(call(load) == 0 && load.flags == XIME_DATA_OPTIONS);
    assert(!strcmp(data, "history"));
    role = 3; clear = request(XIME_DATA_CLEAR); assert(call(clear) == 0 && clear.flags == XIME_DATA_OPTIONS);
    role = 1; load = request(XIME_DATA_LOAD); assert(call(load) == 0 && !load.length && load.flags == XIME_DATA_OPTIONS);
    account = "bob"; load = request(XIME_DATA_LOAD);
    assert(call(load) == 0 && !load.length && !(load.flags & XIME_DATA_PREDICTION));
    account = "alice"; load = request(XIME_DATA_LOAD);
    assert(call(load) == 0 && !load.length && (load.flags & XIME_DATA_PREDICTION));
    puts("Private learning store, account isolation, journal, async save and clear-generation tests passed");
}
'''
            (tmp / 'test.cpp').write_text(source)
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                            '-I', str(tmp), '-I', str(ROOT), '-I', str(ROOT / 'OpenXJ380/kernel'),
                            str(tmp / 'test.cpp'), str(ROOT / 'OpenXJ380/kernel/ime_config.cpp'),
                            str(ROOT / 'graphics/ime/platform.cpp'),
                            str(ROOT / 'OpenXJ380/lib/xapi_json.cpp'), '-o', str(tmp / 'test')], check=True)
            subprocess.run([str(tmp / 'test')], check=True,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
            subprocess.run([str(tmp / 'test'), '--generic'], check=True,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})


if __name__ == '__main__':
    unittest.main()
