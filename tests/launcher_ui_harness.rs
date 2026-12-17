// SPDX-License-Identifier: Apache-2.0
// The production callback and main-thread dispatcher above are used unchanged.
use super::*;
use std::sync::Mutex;
use std::thread::{self, ThreadId};

struct Backend {
    owner: Option<ThreadId>,
    launches: usize,
    writes: usize,
    power: usize,
    result: i64,
    inject_during_launch: bool,
}

static BACKEND: Mutex<Backend> = Mutex::new(Backend {
    owner: None,
    launches: 0,
    writes: 0,
    power: 0,
    result: 1,
    inject_during_launch: false,
});

fn owner() {
    assert_eq!(BACKEND.lock().unwrap().owner, Some(thread::current().id()));
}

#[unsafe(export_name = "xj380_clear_shortcut_icons")]
extern "C" fn clear_shortcut_icons() {
    owner();
}

#[unsafe(export_name = "xj380_shortcut_error")]
extern "C" fn shortcut_error(_error: c_int) -> *const c_char {
    c"shortcut.error.invalid".as_ptr()
}

#[unsafe(export_name = "xj380_draw_shortcut_icon")]
extern "C" fn draw_shortcut_icon(_handle: Hdl, _x: i32, _y: i32, _size: u32, _path: *const c_char) -> c_int {
    owner();
    0
}

fn callback(events: &[(u64, u64, u64)]) {
    thread::scope(|scope| {
        scope
            .spawn(|| {
                for &(kind, first, second) in events {
                    message_handler(kind, first, second);
                }
            })
            .join()
            .unwrap();
    });
}

fn reset() {
    while !matches!(INPUTS.next(), input::Pending::Empty) {}
    *BACKEND.lock().unwrap() = Backend {
        owner: Some(thread::current().id()),
        launches: 0,
        writes: 0,
        power: 0,
        result: 1,
        inject_during_launch: false,
    };
    unsafe {
        STATE = LauncherState::new();
        STATE.recents_loaded = true;
        STATE.results[0] = EntryRef::Static(
            ENTRIES
                .iter()
                .position(|entry| entry.path == b"/apps/builtin/calc/calc.elf")
                .unwrap(),
        );
        STATE.result_count = 1;
    }
}

#[unsafe(export_name = "xj380_launch_desktop_entry")]
extern "C" fn launch(_path: *mut c_char, _args: *mut *mut c_char) -> i64 {
    owner();
    let (result, inject) = {
        let mut backend = BACKEND.lock().unwrap();
        backend.launches += 1;
        (backend.result, backend.inject_during_launch)
    };
    if inject {
        // A callback arrives while main is blocked in the launch syscall.
        // It must neither start a second child nor close the parent's window.
        callback(&[(MSG_KEYDOWN, 0, XKEY_ENTER), (MSG_SPCHAR, 0, b'\n' as u64)]);
        assert_eq!(BACKEND.lock().unwrap().launches, 1);
        assert!(!unsafe { STATE.exit });
    }
    result
}

#[unsafe(export_name = "xapi_PowerAction")]
extern "C" fn power(_action: u64) -> u64 {
    owner();
    BACKEND.lock().unwrap().power += 1;
    0
}

#[unsafe(export_name = "xapi_WriteFile")]
extern "C" fn write(_name: *mut c_char, _buffer: *mut c_char, size: u64, _offset: u64) -> u64 {
    owner();
    BACKEND.lock().unwrap().writes += 1;
    size
}

#[unsafe(export_name = "xapi_GetCurrentUser")]
unsafe extern "C" fn current_user(output: *mut u8) {
    owner();
    unsafe {
        core::ptr::write_bytes(output, 0, 68);
        core::ptr::copy_nonoverlapping(b"test".as_ptr(), output, 4);
    }
}

#[unsafe(export_name = "xapi_SearchFile")]
unsafe extern "C" fn search(_path: *mut c_char, count: *mut i32, directory: *mut *mut DirNode) {
    owner();
    unsafe {
        *count = 0;
        *directory = core::ptr::null_mut();
    }
}

#[unsafe(export_name = "xapi_SearchFile_freem")]
extern "C" fn free_search(_directory: *mut DirNode, _count: i32) {
    owner();
}

#[unsafe(export_name = "xapi_OpenFile")]
extern "C" fn open_file(_path: *mut c_char) -> *mut XFile {
    owner();
    core::ptr::null_mut()
}

#[unsafe(export_name = "xapi_CloseFile")]
extern "C" fn close_file(_file: *mut XFile) {
    owner();
}

#[test]
fn real_callback_dispatch_exit_and_retry_stay_on_main() {
    reset();
    BACKEND.lock().unwrap().inject_during_launch = true;
    callback(&[(MSG_KEYDOWN, 0, XKEY_ENTER), (MSG_SPCHAR, 0, b'\n' as u64)]);
    assert_eq!(BACKEND.lock().unwrap().launches, 0);
    assert!(!unsafe { STATE.exit });
    process_pending_inputs();
    assert!(unsafe { STATE.exit });
    assert_eq!(BACKEND.lock().unwrap().launches, 1);
    assert_eq!(BACKEND.lock().unwrap().writes, 1);
    process_pending_inputs();
    assert_eq!(BACKEND.lock().unwrap().launches, 1);

    reset();
    BACKEND.lock().unwrap().result = -5;
    callback(&[(MSG_KEYDOWN, 0, b'\n' as u64), (MSG_SPCHAR, 0, b'\n' as u64)]);
    process_pending_inputs();
    assert_eq!(BACKEND.lock().unwrap().launches, 1);
    assert!(!unsafe { STATE.exit });
    BACKEND.lock().unwrap().result = 1;
    callback(&[(MSG_KEYDOWN, 0, XKEY_ENTER)]);
    process_pending_inputs();
    assert_eq!(BACKEND.lock().unwrap().launches, 2);
    assert!(unsafe { STATE.exit });

    reset();
    unsafe {
        STATE.shortcut_error = -2;
        build_results(&mut STATE);
        let expected = rust_i18n::tr_key_lang(current_language(), c"shortcut.error.invalid");
        assert!(STATE.status.starts_with(expected.to_bytes()));
    }
    query_push(b'x');
    assert_eq!(unsafe { STATE.shortcut_error }, 0);

    // Fresh launchers may start the same application repeatedly, without a
    // single-instance restriction or a time-based launch gate.
    for _ in 0..4 {
        reset();
        callback(&[(MSG_KEYDOWN, 0, XKEY_ENTER)]);
        process_pending_inputs();
        assert_eq!(BACKEND.lock().unwrap().launches, 1);
    }

    reset();
    callback(&[
        (MSG_CHAR, 0, b'a' as u64),
        (MSG_CHAR, 0, b'b' as u64),
        (MSG_SPCHAR, 0, b'\x08' as u64),
    ]);
    assert_eq!(unsafe { STATE.query_len }, 0);
    process_pending_inputs();
    assert_eq!(unsafe { STATE.query_len }, 1);
    assert_eq!(unsafe { STATE.query[0] }, b'a');

    reset();
    for _ in 0..input::CAPACITY {
        message_handler(MSG_KEYDOWN, 0, XKEY_DOWN);
    }
    message_handler(MSG_KEYDOWN, 0, XKEY_ENTER);
    process_pending_inputs();
    assert!(unsafe { STATE.exit });
    assert_eq!(BACKEND.lock().unwrap().launches, 0);
    assert_eq!(BACKEND.lock().unwrap().power, 0);
}

#[test]
fn queue_preserves_concurrent_producers_fifo_and_wraparound() {
    let queue = input::Queue::new();
    for batch in 1..65 {
        let count = batch % 8 + 1;
        thread::scope(|scope| {
            for producer in 0..4 {
                let queue = &queue;
                scope.spawn(move || {
                    for ordinal in 0..count {
                        assert!(queue.push(input::Event {
                            kind: batch,
                            first: producer,
                            second: ordinal
                        }));
                    }
                });
            }
        });
        let mut next = [0; 4];
        for _ in 0..4 * count {
            let input::Pending::Event(event) = queue.next() else {
                panic!("missing event")
            };
            assert_eq!(event.kind, batch);
            assert_eq!(event.second, next[event.first as usize]);
            next[event.first as usize] += 1;
        }
        assert_eq!(next, [count; 4]);
        assert!(matches!(queue.next(), input::Pending::Empty));
    }
    for ordinal in 0..input::CAPACITY {
        assert!(queue.push(input::Event {
            kind: 0,
            first: 0,
            second: ordinal as u64
        }));
    }
    assert!(!queue.push(input::Event {
        kind: 1,
        first: 0,
        second: 0
    }));
    assert!(matches!(queue.next(), input::Pending::Overflow));
    assert!(matches!(queue.next(), input::Pending::Empty));
    assert!(queue.push(input::Event {
        kind: 2,
        first: 0,
        second: 0
    }));
    assert!(matches!(
        queue.next(),
        input::Pending::Event(input::Event { kind: 2, .. })
    ));
}
